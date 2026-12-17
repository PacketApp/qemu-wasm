/*
 * Netdev "wasmring": a NIC of a wasm build connected to its host page through
 * the rings nic[i].rx and nic[i].tx of the VmShm region.
 *
 * -netdev wasmring,id=n0,nic=0
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Packet contributors
 */

#include "qemu/osdep.h"
#include "net/net.h"
#include "clients.h"
#include "qapi/error.h"
#include "sysemu/wasm-vmshm.h"

typedef struct WasmRingState {
    NetClientState nc;
    uint32_t nic;
    bool registered;
} WasmRingState;

static ssize_t wasmring_receive(NetClientState *nc, const uint8_t *buf,
                                size_t size)
{
    WasmRingState *s = DO_UPCAST(WasmRingState, nc, nc);

    /*
     * Always accept: a frame the ring cannot take is dropped and counted, so
     * the net layer never queues a guest frame.
     */
    wasm_vmshm_nic_transmit(s->nic, buf, size);
    return size;
}

static void wasmring_cleanup(NetClientState *nc)
{
    WasmRingState *s = DO_UPCAST(WasmRingState, nc, nc);

    if (s->registered) {
        wasm_vmshm_del_nic(s->nic);
    }
}

static NetClientInfo net_wasmring_info = {
    .type = NET_CLIENT_DRIVER_WASMRING,
    .size = sizeof(WasmRingState),
    .receive = wasmring_receive,
    .cleanup = wasmring_cleanup,
};

int net_init_wasmring(const Netdev *netdev, const char *name,
                      NetClientState *peer, Error **errp)
{
    const NetdevWasmRingOptions *opts = &netdev->u.wasmring;
    NetClientState *nc;
    WasmRingState *s;

    nc = qemu_new_net_client(&net_wasmring_info, peer, "wasmring", name);
    s = DO_UPCAST(WasmRingState, nc, nc);
    s->nic = opts->nic;
    if (!wasm_vmshm_add_nic(opts->nic, nc, errp)) {
        qemu_del_net_client(nc);
        return -1;
    }
    s->registered = true;
    qemu_set_info_str(nc, "wasmring nic=%u", opts->nic);
    return 0;
}
