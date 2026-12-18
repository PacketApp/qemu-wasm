/*
 * VmShm region of a wasm build: allocation, hand-over to the host page, the
 * wasmring-rx thread and the delivery of frames to the NICs and of serial
 * input to the serial port.
 *
 * The region is shared between this instance and the page that runs it, and
 * is described by include/packet_vmshm.h. QEMU allocates it once, when every
 * backend exists and before the guest runs, and passes it to the page's main
 * thread with Module.onVmShm(HEAPU8.buffer, offset). Host frames arrive in
 * nic[i].rx rings and are delivered by a dedicated thread; guest frames are
 * written to nic[i].tx rings. The serial port works the same way through
 * serial.in and serial.out.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Packet contributors
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/memalign.h"
#include "qemu/notify.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "chardev/char.h"
#include "hw/qdev-core.h"
#include "net/net.h"
#include "sysemu/reset.h"
#include "sysemu/sysemu.h"
#include "sysemu/wasm-vmshm.h"
#include "packet_vmshm.h"
#include <emscripten.h>
#include <emscripten/threading.h>
#include <math.h>

/* Records delivered to one NIC before the BQL is released. */
#define WASM_VMSHM_BATCH 64
/* The smallest frame a NIC model can read: an Ethernet header. */
#define WASM_VMSHM_MIN_FRAME 14
/*
 * How long the RX thread waits for the doorbell while a serial record is
 * blocked. pl011 can make room in its FIFO without a read, and nothing then
 * rings the doorbell.
 */
#define WASM_VMSHM_SERIAL_RETRY_MS 20

typedef struct WasmVmShm {
    void *base;
    uint32_t nic_count;
    packet_vmshm_ring rx[PACKET_VMSHM_MAX_NICS];
    packet_vmshm_ring tx[PACKET_VMSHM_MAX_NICS];
    /* The three below are read and written only with the BQL held. */
    NetClientState *nics[PACKET_VMSHM_MAX_NICS];
    bool nic_blocked[PACKET_VMSHM_MAX_NICS];
    /* Frame being delivered, owned by the RX thread (not on its small stack). */
    uint8_t rx_frame[PACKET_VMSHM_NIC_RX_MAX_PAYLOAD];
    bool notifier_added;
    Notifier ready_notifier;
    QemuThread rx_thread;
    packet_vmshm_ring serial_in;
    packet_vmshm_ring serial_out;
    /* The two below are read and written only with the BQL held. */
    Chardev *serial;
    bool serial_blocked;
    /*
     * The serial.in record being delivered, owned by the RX thread: peeked,
     * copied to serial_buf (not on its small stack) and consumed once every
     * byte is delivered.
     */
    packet_vmshm_record serial_record;
    uint8_t serial_buf[PACKET_VMSHM_SERIAL_IN_MAX_PAYLOAD];
    uint32_t serial_len;
    uint32_t serial_pos;
    bool serial_have;
} WasmVmShm;

static WasmVmShm vmshm;

static packet_vmshm_control *wasm_vmshm_control(void)
{
    uint8_t *base = vmshm.base;

    return PACKET_VMSHM_VIEW(packet_vmshm_control *,
                             base + PACKET_VMSHM_CONTROL_OFFSET);
}

static void wasm_vmshm_ring_doorbell(packet_vmshm_doorbell which)
{
    packet_vmshm_doorbell_ring(vmshm.base, which);
    emscripten_futex_wake(packet_vmshm_doorbell_address(vmshm.base, which),
                          INT_MAX);
}

/* Called with the BQL held, by the net layer, when a queued frame is gone. */
static void wasm_vmshm_sent(NetClientState *nc, ssize_t len)
{
    uint32_t i;

    for (i = 0; i < PACKET_VMSHM_MAX_NICS; i++) {
        if (vmshm.nics[i] == nc && vmshm.nic_blocked[i]) {
            vmshm.nic_blocked[i] = false;
            wasm_vmshm_ring_doorbell(PACKET_VMSHM_DOORBELL_GUEST);
            return;
        }
    }
}

/*
 * Delivers up to WASM_VMSHM_BATCH records of nic[@i].rx.
 * Returns true if a record was consumed. Called with the BQL held.
 */
static bool wasm_vmshm_deliver_nic(uint32_t i)
{
    packet_vmshm_ring *ring = &vmshm.rx[i];
    bool progress = false;
    int n;

    for (n = 0; n < WASM_VMSHM_BATCH && !vmshm.nic_blocked[i]; n++) {
        packet_vmshm_record record;
        packet_vmshm_status status = packet_vmshm_ring_peek(ring, &record);
        bool queued = false;

        if (status == PACKET_VMSHM_EMPTY) {
            break;
        }
        if (status != PACKET_VMSHM_OK) {
            error_report("wasmring: nic[%u].rx is corrupt", i);
            abort();
        }
        if (record.length >= WASM_VMSHM_MIN_FRAME && vmshm.nics[i]) {
            /*
             * The page can write to the ring while the NIC reads the frame,
             * so deliver a copy, as tap does from its own buffer. A return
             * of 0 means the net layer queued a copy and calls
             * wasm_vmshm_sent.
             */
            memcpy(vmshm.rx_frame, record.payload, record.length);
            queued = qemu_send_packet_async(vmshm.nics[i], vmshm.rx_frame,
                                            record.length,
                                            wasm_vmshm_sent) == 0;
        }
        packet_vmshm_ring_consume(ring, &record);
        __atomic_add_fetch(&wasm_vmshm_control()->frames_rx, 1,
                           __ATOMIC_RELAXED);
        progress = true;
        if (queued) {
            vmshm.nic_blocked[i] = true;
        }
    }
    return progress;
}

/*
 * Delivers up to WASM_VMSHM_BATCH records of serial.in to the serial port.
 * A record leaves the ring only when every byte of it is delivered.
 * Returns true if a byte was delivered or a record consumed. Called with the
 * BQL held.
 */
static bool wasm_vmshm_deliver_serial(void)
{
    bool progress = false;
    int n;

    for (n = 0; n < WASM_VMSHM_BATCH; n++) {
        if (!vmshm.serial_have) {
            packet_vmshm_status status =
                packet_vmshm_ring_peek(&vmshm.serial_in, &vmshm.serial_record);

            if (status == PACKET_VMSHM_EMPTY) {
                break;
            }
            if (status != PACKET_VMSHM_OK) {
                error_report("wasmring: serial.in is corrupt");
                abort();
            }
            /* The page can write to the ring while the frontend reads. */
            vmshm.serial_len = vmshm.serial_record.length;
            memcpy(vmshm.serial_buf, vmshm.serial_record.payload,
                   vmshm.serial_len);
            vmshm.serial_pos = 0;
            vmshm.serial_have = true;
        }
        if (!vmshm.serial) {
            vmshm.serial_pos = vmshm.serial_len;
        }
        while (vmshm.serial_pos < vmshm.serial_len) {
            int can = qemu_chr_be_can_write(vmshm.serial);
            uint32_t count;

            if (can <= 0) {
                break;
            }
            count = MIN((uint32_t)can, vmshm.serial_len - vmshm.serial_pos);
            qemu_chr_be_write(vmshm.serial,
                              vmshm.serial_buf + vmshm.serial_pos, count);
            vmshm.serial_pos += count;
            progress = true;
        }
        if (vmshm.serial_pos < vmshm.serial_len) {
            vmshm.serial_blocked = true;
            break;
        }
        packet_vmshm_ring_consume(&vmshm.serial_in, &vmshm.serial_record);
        vmshm.serial_have = false;
        vmshm.serial_blocked = false;
        progress = true;
    }
    return progress;
}

static void *wasm_vmshm_rx_thread(void *opaque)
{
    uint32_t *guest_doorbell =
        packet_vmshm_doorbell_address(vmshm.base, PACKET_VMSHM_DOORBELL_GUEST);

    rcu_register_thread();
    for (;;) {
        uint32_t seen = packet_vmshm_doorbell_load(vmshm.base,
                                                   PACKET_VMSHM_DOORBELL_GUEST);
        bool progress = false;
        bool blocked;
        uint32_t i;

        qemu_mutex_lock_iothread();
        progress |= wasm_vmshm_deliver_serial();
        for (i = 0; i < vmshm.nic_count; i++) {
            progress |= wasm_vmshm_deliver_nic(i);
        }
        blocked = vmshm.serial_blocked;
        qemu_mutex_unlock_iothread();
        if (!progress) {
            emscripten_futex_wait(guest_doorbell, seen,
                                  blocked ? WASM_VMSHM_SERIAL_RETRY_MS
                                          : INFINITY);
        }
    }
    return NULL;
}

static void wasm_vmshm_machine_ready(Notifier *notifier, void *data)
{
    uint32_t n = 0;
    uint32_t i;
    int handed;

    for (i = 0; i < PACKET_VMSHM_MAX_NICS; i++) {
        if (vmshm.nics[i]) {
            n++;
        }
    }
    if (n == 0) {
        if (vmshm.serial) {
            error_report("wasmring: the wasmring chardev needs a wasmring "
                         "netdev with nic=0");
            exit(1);
        }
        /* The only wasmring netdev was deleted before the machine was ready. */
        return;
    }
    for (i = 0; i < n; i++) {
        if (!vmshm.nics[i]) {
            error_report("wasmring: nic=%u is missing; the wasmring netdevs "
                         "must use nic=0 to %u", i, n - 1);
            exit(1);
        }
    }

    vmshm.nic_count = n;
    vmshm.base = qemu_memalign(PACKET_VMSHM_ALIGN, packet_vmshm_size(n));
    if (packet_vmshm_init(vmshm.base, packet_vmshm_size(n), n) !=
        PACKET_VMSHM_OK) {
        abort();
    }
    for (i = 0; i < n; i++) {
        if (packet_vmshm_ring_at(vmshm.base, n, PACKET_VMSHM_RING_NIC_RX(i),
                                 &vmshm.rx[i]) != PACKET_VMSHM_OK ||
            packet_vmshm_ring_at(vmshm.base, n, PACKET_VMSHM_RING_NIC_TX(i),
                                 &vmshm.tx[i]) != PACKET_VMSHM_OK) {
            abort();
        }
    }
    if (packet_vmshm_ring_at(vmshm.base, n, PACKET_VMSHM_RING_SERIAL_IN,
                             &vmshm.serial_in) != PACKET_VMSHM_OK ||
        packet_vmshm_ring_at(vmshm.base, n, PACKET_VMSHM_RING_SERIAL_OUT,
                             &vmshm.serial_out) != PACKET_VMSHM_OK) {
        abort();
    }

    /* Returns after the page has attached to the region. */
    handed = MAIN_THREAD_EM_ASM_INT({
        var f = Module['onVmShm'];
        if (typeof f !== 'function') {
            return 0;
        }
        try {
            f(HEAPU8.buffer, $0 >>> 0);
        } catch (e) {
            err('onVmShm: ' + e);
            return -1;
        }
        return 1;
    }, vmshm.base);
    if (handed == 0) {
        error_report("wasmring: Module.onVmShm is not defined");
        exit(1);
    } else if (handed < 0) {
        error_report("wasmring: Module.onVmShm failed");
        exit(1);
    }

    /* The page's wakeup check waits for this first ring. */
    wasm_vmshm_ring_doorbell(PACKET_VMSHM_DOORBELL_HOST);
    qemu_thread_create(&vmshm.rx_thread, "wasmring-rx", wasm_vmshm_rx_thread,
                       NULL, QEMU_THREAD_DETACHED);
}

static void wasm_vmshm_add_notifier(void)
{
    if (!vmshm.notifier_added) {
        vmshm.notifier_added = true;
        vmshm.ready_notifier.notify = wasm_vmshm_machine_ready;
        qemu_add_machine_init_done_notifier(&vmshm.ready_notifier);
    }
}

bool wasm_vmshm_add_nic(uint32_t nic, NetClientState *nc, Error **errp)
{
    if (phase_check(PHASE_MACHINE_READY)) {
        error_setg(errp, "wasmring netdevs can only be added on the command "
                   "line");
        return false;
    }
    if (nic >= PACKET_VMSHM_MAX_NICS) {
        error_setg(errp, "nic=%u is out of range (0 to %u)", nic,
                   PACKET_VMSHM_MAX_NICS - 1);
        return false;
    }
    if (vmshm.nics[nic]) {
        error_setg(errp, "nic=%u is used by another wasmring netdev", nic);
        return false;
    }
    vmshm.nics[nic] = nc;
    wasm_vmshm_add_notifier();
    return true;
}

void wasm_vmshm_del_nic(uint32_t nic)
{
    vmshm.nics[nic] = NULL;
    vmshm.nic_blocked[nic] = false;
}

void wasm_vmshm_nic_transmit(uint32_t nic, const uint8_t *buf, size_t size)
{
    packet_vmshm_status status;

    if (!vmshm.base) {
        return;
    }
    status = packet_vmshm_ring_write_or_drop(&vmshm.tx[nic], buf, size);
    if (status == PACKET_VMSHM_CORRUPT) {
        error_report("wasmring: nic[%u].tx is corrupt", nic);
        abort();
    }
    if (status == PACKET_VMSHM_OK) {
        __atomic_add_fetch(&wasm_vmshm_control()->frames_tx, 1,
                           __ATOMIC_RELAXED);
        wasm_vmshm_ring_doorbell(PACKET_VMSHM_DOORBELL_HOST);
    }
}

/*
 * pl011_reset empties the FIFO without a read, so a blocked serial record
 * would wait until the host writes again. The kick is safe even though this
 * handler runs before pl011_reset: the main thread holds the BQL for the whole
 * qemu_system_reset, so the RX thread sees the emptied FIFO when it runs.
 */
static void wasm_vmshm_serial_reset(void *opaque)
{
    wasm_vmshm_serial_kick();
}

bool wasm_vmshm_add_serial(Chardev *chr, Error **errp)
{
    if (phase_check(PHASE_MACHINE_READY)) {
        error_setg(errp, "wasmring chardevs can only be added on the command "
                   "line");
        return false;
    }
    if (vmshm.serial) {
        error_setg(errp, "only one wasmring chardev is allowed");
        return false;
    }
    vmshm.serial = chr;
    wasm_vmshm_add_notifier();
    qemu_register_reset(wasm_vmshm_serial_reset, NULL);
    return true;
}

void wasm_vmshm_del_serial(void)
{
    vmshm.serial = NULL;
    vmshm.serial_blocked = false;
}

void wasm_vmshm_serial_write(const uint8_t *buf, size_t len)
{
    bool written = false;

    if (!vmshm.base) {
        return;
    }
    while (len > 0) {
        size_t count = MIN(len, PACKET_VMSHM_SERIAL_OUT_MAX_PAYLOAD);
        packet_vmshm_status status =
            packet_vmshm_ring_write_or_drop(&vmshm.serial_out, buf, count);

        if (status == PACKET_VMSHM_CORRUPT) {
            error_report("wasmring: serial.out is corrupt");
            abort();
        }
        written |= status == PACKET_VMSHM_OK;
        buf += count;
        len -= count;
    }
    if (written) {
        wasm_vmshm_ring_doorbell(PACKET_VMSHM_DOORBELL_HOST);
    }
}

void wasm_vmshm_serial_kick(void)
{
    if (vmshm.base && vmshm.serial_blocked) {
        vmshm.serial_blocked = false;
        wasm_vmshm_ring_doorbell(PACKET_VMSHM_DOORBELL_GUEST);
    }
}
