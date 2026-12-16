// SPDX-License-Identifier: GPL-2.0-or-later
/**
 * @file packet_vmshm.h
 * @brief VmShm: the shared-memory region between a QEMU wasm instance and its VM host page.
 *
 * One region per VM lives inside the instance's own memory. It holds a header with two doorbells, a control block and
 * single-producer single-consumer rings for serial input, serial output and, per NIC, frames in both directions. This
 * header is normative for the layout; the VM host's TypeScript mirror follows it, and both are tested against the
 * same layout and ring vectors.
 *
 * Everything is `static inline` and there is no platform call: waiting on and waking a doorbell is left to the caller
 * (`emscripten_futex_wait` and `emscripten_futex_wake` in QEMU, `Atomics.waitAsync` and `Atomics.notify` in the host).
 * Atomics are the GCC and Clang `__atomic_*` builtins. The header compiles as C11 and as C++23.
 *
 * Threads: every ring has one producer thread and one consumer thread at a time. The functions take no lock, allocate
 * nothing and never block.
 */

#ifndef PACKET_VMSHM_H
#define PACKET_VMSHM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(__BYTE_ORDER__) || !defined(__ORDER_LITTLE_ENDIAN__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "packet_vmshm.h supports little-endian targets only"
#endif

#ifdef __cplusplus
#define PACKET_VMSHM_CAST(type, value) static_cast<type>(value)
#define PACKET_VMSHM_ADDRESS(pointer) reinterpret_cast<uintptr_t>(pointer)
#define PACKET_VMSHM_VIEW(type, pointer) static_cast<type>(static_cast<void*>(pointer))
#define PACKET_VMSHM_STATIC_ASSERT(condition, message) static_assert(condition, message)
extern "C" {
#else
#define PACKET_VMSHM_CAST(type, value) ((type)(value))
#define PACKET_VMSHM_ADDRESS(pointer) ((uintptr_t)(pointer))
#define PACKET_VMSHM_VIEW(type, pointer) ((type)(pointer))
#define PACKET_VMSHM_STATIC_ASSERT(condition, message) _Static_assert(condition, message)
#endif

/** First word of the region: the bytes 'P', 'K', 'V', 'M'. */
#define PACKET_VMSHM_MAGIC 0x4D564B50U
/** Layout version; any change to the layout increments it. */
#define PACKET_VMSHM_VERSION 1U
/** Alignment of the region, of every ring and of every size. */
#define PACKET_VMSHM_ALIGN 64U
/** Largest number of NICs (and of `wasmring` netdevs) per VM. */
#define PACKET_VMSHM_MAX_NICS 4U
/** Size of the region header. */
#define PACKET_VMSHM_HEADER_BYTES 64U
/** Offset of the control block. */
#define PACKET_VMSHM_CONTROL_OFFSET 64U
/** Size of the control block. */
#define PACKET_VMSHM_CONTROL_BYTES 128U
/** Offset of the ring descriptors. */
#define PACKET_VMSHM_DESCRIPTOR_OFFSET 256U
/** Size of one ring descriptor. */
#define PACKET_VMSHM_DESCRIPTOR_BYTES 16U
/** Size of a ring header; the ring's data follows it. */
#define PACKET_VMSHM_RING_HEADER_BYTES 64U
/** Size of a record header: `u16 length`, `u16 meta`. */
#define PACKET_VMSHM_RECORD_HEADER_BYTES 4U
/** The `length` value of a padding record, which extends to the end of the data. */
#define PACKET_VMSHM_PADDING 0xFFFFU
/** Largest capacity of a ring. */
#define PACKET_VMSHM_MAX_CAPACITY (1U << 30U)

/** Ring index of `serial.in` (host to guest). */
#define PACKET_VMSHM_RING_SERIAL_IN 0U
/** Ring index of `serial.out` (guest to host). */
#define PACKET_VMSHM_RING_SERIAL_OUT 1U
/** Ring index of the receive ring (host to guest) of NIC @p i. */
#define PACKET_VMSHM_RING_NIC_RX(i) (2U + (2U * (i)))
/** Ring index of the transmit ring (guest to host) of NIC @p i. */
#define PACKET_VMSHM_RING_NIC_TX(i) (3U + (2U * (i)))

/** Data bytes of `serial.in`. */
#define PACKET_VMSHM_SERIAL_IN_CAPACITY 16384U
/** Data bytes of `serial.out`. */
#define PACKET_VMSHM_SERIAL_OUT_CAPACITY 65536U
/** Data bytes of a `nic.rx` ring. */
#define PACKET_VMSHM_NIC_RX_CAPACITY 262144U
/** Data bytes of a `nic.tx` ring. */
#define PACKET_VMSHM_NIC_TX_CAPACITY 262144U
/** Largest payload of `serial.in`. */
#define PACKET_VMSHM_SERIAL_IN_MAX_PAYLOAD 4096U
/** Largest payload of `serial.out`. */
#define PACKET_VMSHM_SERIAL_OUT_MAX_PAYLOAD 4096U
/** Largest payload of a `nic.rx` ring: the engine's largest frame, 1522 bytes. */
#define PACKET_VMSHM_NIC_RX_MAX_PAYLOAD 1522U
/** Largest payload of a `nic.tx` ring. */
#define PACKET_VMSHM_NIC_TX_MAX_PAYLOAD 1522U

/** Control block `command` value: nothing to do. */
#define PACKET_VMSHM_COMMAND_NONE 0U
/** Control block `command` value: pause the vCPU. */
#define PACKET_VMSHM_COMMAND_PAUSE 1U
/** Control block `command` value: resume the vCPU. */
#define PACKET_VMSHM_COMMAND_RESUME 2U
/** Control block `command` value: reset the guest. */
#define PACKET_VMSHM_COMMAND_RESET 3U
/** Control block `command` value: quit QEMU. */
#define PACKET_VMSHM_COMMAND_QUIT 4U
/** Control block `state` value: QEMU is starting. */
#define PACKET_VMSHM_STATE_INIT 0U
/** Control block `state` value: the main loop runs. */
#define PACKET_VMSHM_STATE_MAIN_LOOP_RUNNING 1U
/** Control block `state` value: paused. */
#define PACKET_VMSHM_STATE_PAUSED 2U
/** Control block `state` value: quitting. */
#define PACKET_VMSHM_STATE_QUITTING 3U

/** Result of a ring or layout function; no function aborts. */
typedef enum packet_vmshm_status {
    PACKET_VMSHM_OK,        /**< Done; a record was written or is available. */
    PACKET_VMSHM_EMPTY,     /**< Nothing to read. */
    PACKET_VMSHM_FULL,      /**< The record does not fit; nothing was written. */
    PACKET_VMSHM_TOO_LARGE, /**< The payload is above the ring's maximum; nothing was written. */
    PACKET_VMSHM_CORRUPT,   /**< A value from the other side is invalid; the ring must not be used further. */
    PACKET_VMSHM_INVALID,   /**< An argument is invalid. */
} packet_vmshm_status;

/** What a ring carries. */
typedef enum packet_vmshm_kind {
    PACKET_VMSHM_KIND_SERIAL_IN,  /**< Serial bytes, host to guest. */
    PACKET_VMSHM_KIND_SERIAL_OUT, /**< Serial bytes, guest to host. */
    PACKET_VMSHM_KIND_NIC_RX,     /**< Frames, host to guest. */
    PACKET_VMSHM_KIND_NIC_TX,     /**< Frames, guest to host. */
} packet_vmshm_kind;

/** One of the two wakeup counters in the region header. */
typedef enum packet_vmshm_doorbell {
    PACKET_VMSHM_DOORBELL_GUEST, /**< Rung by the host after publishing to a host-to-guest ring. */
    PACKET_VMSHM_DOORBELL_HOST,  /**< Rung by the guest after publishing to a guest-to-host ring. */
} packet_vmshm_doorbell;

/** Region header, at offset 0 (64 bytes). */
typedef struct packet_vmshm_header {
    uint32_t magic;
    uint32_t version;
    uint32_t total_bytes;
    uint32_t nic_count;
    uint32_t ring_count;
    uint32_t flags;
    uint32_t control_offset;
    uint32_t descriptor_offset;
    uint32_t guest_doorbell;
    uint32_t host_doorbell;
    uint32_t reserved[6];
} packet_vmshm_header;

/** Control block, at offset 64 (128 bytes). Its semantics belong to the control thread. */
typedef struct packet_vmshm_control {
    uint32_t command;
    uint32_t command_futex;
    uint32_t state;
    uint32_t heartbeat;
    uint32_t live_tb_modules;
    uint32_t tb_bytes;
    uint32_t ram_touched_bytes;
    uint32_t frames_rx;
    uint32_t frames_tx;
    uint32_t vcpu_running;
    uint32_t reserved[22];
} packet_vmshm_control;

/** Ring descriptor (16 bytes), at offset 256. */
typedef struct packet_vmshm_descriptor {
    uint32_t offset;
    uint32_t capacity;
    uint32_t kind;
    uint32_t nic;
} packet_vmshm_descriptor;

/** Ring header (64 bytes); the ring's data (capacity bytes) follows it. */
typedef struct packet_vmshm_ring_header {
    uint32_t write_index;
    uint32_t read_index;
    uint32_t capacity;
    uint32_t reserved0;
    uint32_t dropped;
    uint32_t flags;
    uint32_t max_payload;
    uint32_t reserved1[9];
} packet_vmshm_ring_header;

/** Where a ring lies in a region of a given NIC count; computed from the constants, never read from shared memory. */
typedef struct packet_vmshm_ring_layout {
    uint32_t offset;
    uint32_t capacity;
    uint32_t kind;
    uint32_t nic;
    uint32_t max_payload;
} packet_vmshm_ring_layout;

/** A thread-local view of one ring. It is never shared; `capacity` and `max_payload` are the view's own values. */
typedef struct packet_vmshm_ring {
    packet_vmshm_ring_header* header;
    uint8_t* data;
    uint32_t capacity;
    uint32_t max_payload;
} packet_vmshm_ring;

/** A record read by packet_vmshm_ring_peek(); valid until it is consumed. */
typedef struct packet_vmshm_record {
    const uint8_t* payload;
    uint32_t length;
    uint32_t meta;
    uint32_t size;
} packet_vmshm_record;

PACKET_VMSHM_STATIC_ASSERT(sizeof(packet_vmshm_header) == 64U, "header is 64 bytes");
PACKET_VMSHM_STATIC_ASSERT(sizeof(packet_vmshm_control) == 128U, "control block is 128 bytes");
PACKET_VMSHM_STATIC_ASSERT(sizeof(packet_vmshm_descriptor) == 16U, "descriptor is 16 bytes");
PACKET_VMSHM_STATIC_ASSERT(sizeof(packet_vmshm_ring_header) == 64U, "ring header is 64 bytes");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, total_bytes) == 8U, "header.totalBytes");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, nic_count) == 12U, "header.nicCount");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, ring_count) == 16U, "header.ringCount");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, control_offset) == 24U, "header.controlOffset");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, descriptor_offset) == 28U, "header.descriptorOffset");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, guest_doorbell) == 32U, "header.guestDoorbell");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, host_doorbell) == 36U, "header.hostDoorbell");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_header, reserved) == 40U, "header.reserved");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_control, command_futex) == 4U, "control.commandFutex");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_control, ram_touched_bytes) == 24U, "control.ramTouchedBytes");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_control, vcpu_running) == 36U, "control.vcpuRunning");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_control, reserved) == 40U, "control.reserved");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_descriptor, nic) == 12U, "descriptor.nic");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, read_index) == 4U, "ring.readIndex");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, capacity) == 8U, "ring.capacity");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, dropped) == 16U, "ring.dropped");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, flags) == 20U, "ring.flags");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, max_payload) == 24U, "ring.maxPayload");
PACKET_VMSHM_STATIC_ASSERT(offsetof(packet_vmshm_ring_header, reserved1) == 28U, "ring.reserved");

/* Internal helpers: not part of the API. */

static inline uint32_t packet_vmshm_align4(uint32_t value) {
    return (value + 3U) & ~3U;
}

static inline uint32_t packet_vmshm_align64(uint32_t value) {
    return (value + 63U) & ~63U;
}

static inline uint32_t packet_vmshm_ring_count(uint32_t nic_count) {
    return 2U + (2U * nic_count);
}

/* The ring table: capacity and maximum payload by kind. */
static inline uint32_t packet_vmshm_capacity_of(uint32_t kind) {
    if (kind == PACKET_VMSHM_KIND_SERIAL_IN) {
        return PACKET_VMSHM_SERIAL_IN_CAPACITY;
    }
    if (kind == PACKET_VMSHM_KIND_SERIAL_OUT) {
        return PACKET_VMSHM_SERIAL_OUT_CAPACITY;
    }
    if (kind == PACKET_VMSHM_KIND_NIC_RX) {
        return PACKET_VMSHM_NIC_RX_CAPACITY;
    }
    return PACKET_VMSHM_NIC_TX_CAPACITY;
}

static inline uint32_t packet_vmshm_max_payload_of(uint32_t kind) {
    if (kind == PACKET_VMSHM_KIND_SERIAL_IN) {
        return PACKET_VMSHM_SERIAL_IN_MAX_PAYLOAD;
    }
    if (kind == PACKET_VMSHM_KIND_SERIAL_OUT) {
        return PACKET_VMSHM_SERIAL_OUT_MAX_PAYLOAD;
    }
    if (kind == PACKET_VMSHM_KIND_NIC_RX) {
        return PACKET_VMSHM_NIC_RX_MAX_PAYLOAD;
    }
    return PACKET_VMSHM_NIC_TX_MAX_PAYLOAD;
}

static inline uint32_t packet_vmshm_kind_of(uint32_t index) {
    if (index < 2U) {
        return index;
    }
    return 2U + ((index - 2U) & 1U);
}

static inline uint32_t packet_vmshm_ring_bytes(uint32_t index) {
    return PACKET_VMSHM_RING_HEADER_BYTES + packet_vmshm_capacity_of(packet_vmshm_kind_of(index));
}

static inline uint32_t packet_vmshm_descriptors_end(uint32_t nic_count) {
    return packet_vmshm_align64(PACKET_VMSHM_DESCRIPTOR_OFFSET +
                                (PACKET_VMSHM_DESCRIPTOR_BYTES * packet_vmshm_ring_count(nic_count)));
}

static inline void packet_vmshm_put_u16(uint8_t* at, uint32_t value) {
    at[0] = PACKET_VMSHM_CAST(uint8_t, value & 0xFFU);
    at[1] = PACKET_VMSHM_CAST(uint8_t, (value >> 8U) & 0xFFU);
}

static inline uint32_t packet_vmshm_get_u16(const uint8_t* at) {
    return PACKET_VMSHM_CAST(uint32_t, at[0]) | (PACKET_VMSHM_CAST(uint32_t, at[1]) << 8U);
}

/**
 * Size of a region for @p nic_count NICs.
 *
 * Pure; any thread.
 *
 * @param nic_count the number of NICs, 1 to PACKET_VMSHM_MAX_NICS.
 * @return the size in bytes (a multiple of 64), or 0 when @p nic_count is out of range.
 */
static inline uint32_t packet_vmshm_size(uint32_t nic_count) {
    uint32_t bytes = 0U;
    uint32_t index = 0U;
    if (nic_count < 1U || nic_count > PACKET_VMSHM_MAX_NICS) {
        return 0U;
    }
    bytes = packet_vmshm_descriptors_end(nic_count);
    for (index = 0U; index < packet_vmshm_ring_count(nic_count); ++index) {
        bytes += packet_vmshm_ring_bytes(index);
    }
    return bytes;
}

/**
 * Computes where ring @p index lies in a region for @p nic_count NICs, from the constants of this header.
 *
 * Pure; any thread. Reads nothing from shared memory.
 *
 * @param nic_count the number of NICs, 1 to PACKET_VMSHM_MAX_NICS.
 * @param index the ring index, 0 to `2 + 2 * nic_count - 1`.
 * @param layout receives the layout.
 * @return PACKET_VMSHM_OK, or PACKET_VMSHM_INVALID when an argument is out of range (@p layout is untouched).
 */
static inline packet_vmshm_status
packet_vmshm_ring_layout_of(uint32_t nic_count, uint32_t index, packet_vmshm_ring_layout* layout) {
    uint32_t offset = 0U;
    uint32_t kind = 0U;
    uint32_t before = 0U;
    if (layout == NULL || nic_count < 1U || nic_count > PACKET_VMSHM_MAX_NICS ||
        index >= packet_vmshm_ring_count(nic_count)) {
        return PACKET_VMSHM_INVALID;
    }
    offset = packet_vmshm_descriptors_end(nic_count);
    for (before = 0U; before < index; ++before) {
        offset += packet_vmshm_ring_bytes(before);
    }
    kind = packet_vmshm_kind_of(index);
    layout->offset = offset;
    layout->capacity = packet_vmshm_capacity_of(kind);
    layout->kind = kind;
    layout->nic = kind >= PACKET_VMSHM_KIND_NIC_RX ? (index - 2U) / 2U : 0U;
    layout->max_payload = packet_vmshm_max_payload_of(kind);
    return PACKET_VMSHM_OK;
}

/**
 * Initialises one stand-alone ring: its header (indices 0, @p capacity, @p max_payload, the rest 0) and the view. The
 * data is not touched. Used by packet_vmshm_init() and by tests.
 *
 * Not thread-safe against any other access to the ring.
 *
 * @param ring receives the view.
 * @param at the ring header, 64-byte aligned, followed by @p capacity bytes of data.
 * @param capacity a power of two from 64 to 2^30.
 * @param max_payload at most `min(0xFFFE, capacity / 2 - 4)`.
 * @return PACKET_VMSHM_OK, or PACKET_VMSHM_INVALID for an invalid argument (nothing is written).
 */
static inline packet_vmshm_status
packet_vmshm_ring_init(packet_vmshm_ring* ring, void* at, uint32_t capacity, uint32_t max_payload) {
    if (ring == NULL || at == NULL || (PACKET_VMSHM_ADDRESS(at) % PACKET_VMSHM_ALIGN) != 0U ||
        capacity < PACKET_VMSHM_ALIGN || capacity > PACKET_VMSHM_MAX_CAPACITY || (capacity & (capacity - 1U)) != 0U ||
        max_payload > 0xFFFEU || max_payload > (capacity / 2U) - PACKET_VMSHM_RECORD_HEADER_BYTES) {
        return PACKET_VMSHM_INVALID;
    }
    ring->header = PACKET_VMSHM_VIEW(packet_vmshm_ring_header*, at);
    ring->data = PACKET_VMSHM_CAST(uint8_t*, at) + PACKET_VMSHM_RING_HEADER_BYTES;
    ring->capacity = capacity;
    ring->max_payload = max_payload;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): Annex K is not portable
    memset(ring->header, 0, sizeof(*ring->header));
    ring->header->capacity = capacity;
    ring->header->max_payload = max_payload;
    return PACKET_VMSHM_OK;
}

/**
 * Initialises a region: the header, the zeroed control block, the descriptors and the ring headers. Ring data is not
 * touched, so its pages stay uncommitted until used.
 *
 * The creator calls it once, before the other side attaches. Not thread-safe against any other access.
 *
 * @param base the start of the region, 64-byte aligned.
 * @param bytes the size of the memory at @p base, at least packet_vmshm_size(@p nic_count).
 * @param nic_count the number of NICs, 1 to PACKET_VMSHM_MAX_NICS.
 * @return PACKET_VMSHM_OK, or PACKET_VMSHM_INVALID for an unaligned base, a @p nic_count out of range or too few
 *         @p bytes (nothing is written).
 */
static inline packet_vmshm_status packet_vmshm_init(void* base, uint32_t bytes, uint32_t nic_count) {
    uint8_t* bytes_at = PACKET_VMSHM_CAST(uint8_t*, base);
    packet_vmshm_header* header = PACKET_VMSHM_CAST(packet_vmshm_header*, base);
    packet_vmshm_descriptor* descriptors = NULL;
    packet_vmshm_ring_layout layout = {0U, 0U, 0U, 0U, 0U};
    packet_vmshm_ring ring = {NULL, NULL, 0U, 0U};
    uint32_t index = 0U;
    if (base == NULL || (PACKET_VMSHM_ADDRESS(base) % PACKET_VMSHM_ALIGN) != 0U || packet_vmshm_size(nic_count) == 0U ||
        bytes < packet_vmshm_size(nic_count)) {
        return PACKET_VMSHM_INVALID;
    }
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): Annex K is not portable
    memset(base, 0, packet_vmshm_descriptors_end(nic_count));
    header->magic = PACKET_VMSHM_MAGIC;
    header->version = PACKET_VMSHM_VERSION;
    header->total_bytes = packet_vmshm_size(nic_count);
    header->nic_count = nic_count;
    header->ring_count = packet_vmshm_ring_count(nic_count);
    header->control_offset = PACKET_VMSHM_CONTROL_OFFSET;
    header->descriptor_offset = PACKET_VMSHM_DESCRIPTOR_OFFSET;
    descriptors = PACKET_VMSHM_VIEW(packet_vmshm_descriptor*, bytes_at + PACKET_VMSHM_DESCRIPTOR_OFFSET);
    for (index = 0U; index < header->ring_count; ++index) {
        (void)packet_vmshm_ring_layout_of(nic_count, index, &layout);
        descriptors[index].offset = layout.offset;
        descriptors[index].capacity = layout.capacity;
        descriptors[index].kind = layout.kind;
        descriptors[index].nic = layout.nic;
        (void)packet_vmshm_ring_init(&ring, bytes_at + layout.offset, layout.capacity, layout.max_payload);
    }
    return PACKET_VMSHM_OK;
}

/**
 * Builds the view of ring @p index of an initialised region from the caller's own @p nic_count and the constants of
 * this header. It reads neither the region header, the descriptors nor the ring header's `capacity` and `max_payload`,
 * so nothing the other side writes can move the view.
 *
 * Any thread.
 *
 * @param base the start of the region, aligned to PACKET_VMSHM_ALIGN (an atomic on a misaligned address traps in wasm).
 * @param nic_count the number of NICs, 1 to PACKET_VMSHM_MAX_NICS.
 * @param index the ring index, 0 to `2 + 2 * nic_count - 1`.
 * @param ring receives the view.
 * @return PACKET_VMSHM_OK, or PACKET_VMSHM_INVALID for a null or unaligned @p base or an out-of-range @p nic_count or
 *         @p index.
 */
static inline packet_vmshm_status
packet_vmshm_ring_at(void* base, uint32_t nic_count, uint32_t index, packet_vmshm_ring* ring) {
    packet_vmshm_ring_layout layout = {0U, 0U, 0U, 0U, 0U};
    uint8_t* bytes_at = PACKET_VMSHM_CAST(uint8_t*, base);
    if (base == NULL || ring == NULL || (PACKET_VMSHM_ADDRESS(base) % PACKET_VMSHM_ALIGN) != 0U ||
        packet_vmshm_ring_layout_of(nic_count, index, &layout) != PACKET_VMSHM_OK) {
        return PACKET_VMSHM_INVALID;
    }
    ring->header = PACKET_VMSHM_VIEW(packet_vmshm_ring_header*, bytes_at + layout.offset);
    ring->data = bytes_at + layout.offset + PACKET_VMSHM_RING_HEADER_BYTES;
    ring->capacity = layout.capacity;
    ring->max_payload = layout.max_payload;
    return PACKET_VMSHM_OK;
}

/**
 * Writes a record if it fits; otherwise writes nothing (back-pressure: the caller keeps the record and retries).
 *
 * Producer thread only. Reads the consumer's `read_index` with acquire semantics and publishes with a release store of
 * `write_index`. The caller rings the doorbell afterwards.
 *
 * @param ring the view.
 * @param payload the bytes, may be null when @p length is 0.
 * @param length the payload length.
 * @return PACKET_VMSHM_OK; PACKET_VMSHM_TOO_LARGE when @p length is above the ring's `max_payload`; PACKET_VMSHM_FULL
 *         when the record, with its padding, does not fit; PACKET_VMSHM_CORRUPT when `read_index` or the ring's own
 *         `write_index` is invalid; PACKET_VMSHM_INVALID for a null ring or payload.
 */
static inline packet_vmshm_status
packet_vmshm_ring_try_write(packet_vmshm_ring* ring, const void* payload, uint32_t length) {
    uint32_t read_index = 0U;
    uint32_t write_index = 0U;
    uint32_t used = 0U;
    uint32_t size = 0U;
    uint32_t offset = 0U;
    uint32_t padding = 0U;
    uint8_t* at = NULL;
    if (ring == NULL || ring->header == NULL || (payload == NULL && length != 0U)) {
        return PACKET_VMSHM_INVALID;
    }
    if (length > ring->max_payload) {
        return PACKET_VMSHM_TOO_LARGE;
    }
    read_index = __atomic_load_n(&ring->header->read_index, __ATOMIC_ACQUIRE);
    write_index = __atomic_load_n(&ring->header->write_index, __ATOMIC_RELAXED);
    used = write_index - read_index;
    if (used > ring->capacity || (read_index & 3U) != 0U || (write_index & 3U) != 0U) {
        return PACKET_VMSHM_CORRUPT;
    }
    size = PACKET_VMSHM_RECORD_HEADER_BYTES + packet_vmshm_align4(length);
    offset = write_index & (ring->capacity - 1U);
    padding = ring->capacity - offset < size ? ring->capacity - offset : 0U;
    if (used + padding + size > ring->capacity) {
        return PACKET_VMSHM_FULL;
    }
    if (padding != 0U) {
        packet_vmshm_put_u16(ring->data + offset, PACKET_VMSHM_PADDING);
        packet_vmshm_put_u16(ring->data + offset + 2U, 0U);
        offset = 0U;
    }
    at = ring->data + offset;
    packet_vmshm_put_u16(at, length);
    packet_vmshm_put_u16(at + 2U, 0U);
    if (length != 0U) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): Annex K is not portable
        memcpy(at + PACKET_VMSHM_RECORD_HEADER_BYTES, payload, length);
    }
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): Annex K is not portable
    memset(at + PACKET_VMSHM_RECORD_HEADER_BYTES + length, 0, packet_vmshm_align4(length) - length);
    __atomic_store_n(&ring->header->write_index, write_index + padding + size, __ATOMIC_RELEASE);
    return PACKET_VMSHM_OK;
}

/**
 * As packet_vmshm_ring_try_write(), and a record refused as full or too large is counted in the ring's `dropped`
 * (a lost record, not back-pressure).
 *
 * Producer thread only.
 *
 * @param ring the view.
 * @param payload the bytes, may be null when @p length is 0.
 * @param length the payload length.
 * @return the status of packet_vmshm_ring_try_write().
 */
static inline packet_vmshm_status
packet_vmshm_ring_write_or_drop(packet_vmshm_ring* ring, const void* payload, uint32_t length) {
    packet_vmshm_status status = packet_vmshm_ring_try_write(ring, payload, length);
    if (status == PACKET_VMSHM_FULL || status == PACKET_VMSHM_TOO_LARGE) {
        (void)__atomic_add_fetch(&ring->header->dropped, 1U, __ATOMIC_RELAXED);
    }
    return status;
}

/**
 * Looks at the next record without consuming it. A padding record at the head is consumed on the way.
 *
 * Consumer thread only. Reads `write_index` with acquire semantics; every value read from the other side is checked.
 * The payload points into the ring and stays valid until packet_vmshm_ring_consume(): copy what you keep.
 *
 * @param ring the view.
 * @param record receives the record.
 * @return PACKET_VMSHM_OK; PACKET_VMSHM_EMPTY; PACKET_VMSHM_CORRUPT when an index, a length or a padding is invalid;
 *         PACKET_VMSHM_INVALID for a null argument.
 */
static inline packet_vmshm_status packet_vmshm_ring_peek(packet_vmshm_ring* ring, packet_vmshm_record* record) {
    uint32_t write_index = 0U;
    uint32_t read_index = 0U;
    uint32_t used = 0U;
    uint32_t offset = 0U;
    uint32_t length = 0U;
    uint32_t size = 0U;
    if (ring == NULL || ring->header == NULL || record == NULL) {
        return PACKET_VMSHM_INVALID;
    }
    write_index = __atomic_load_n(&ring->header->write_index, __ATOMIC_ACQUIRE);
    read_index = __atomic_load_n(&ring->header->read_index, __ATOMIC_RELAXED);
    for (;;) {
        used = write_index - read_index;
        if (used > ring->capacity || (write_index & 3U) != 0U || (read_index & 3U) != 0U) {
            return PACKET_VMSHM_CORRUPT;
        }
        if (used == 0U) {
            return PACKET_VMSHM_EMPTY;
        }
        offset = read_index & (ring->capacity - 1U);
        length = packet_vmshm_get_u16(ring->data + offset);
        if (length != PACKET_VMSHM_PADDING) {
            break;
        }
        size = ring->capacity - offset;
        if (size > used) {
            return PACKET_VMSHM_CORRUPT;
        }
        read_index += size;
        __atomic_store_n(&ring->header->read_index, read_index, __ATOMIC_RELEASE);
    }
    size = PACKET_VMSHM_RECORD_HEADER_BYTES + packet_vmshm_align4(length);
    if (length > ring->max_payload || size > used || size > ring->capacity - offset) {
        return PACKET_VMSHM_CORRUPT;
    }
    record->payload = ring->data + offset + PACKET_VMSHM_RECORD_HEADER_BYTES;
    record->length = length;
    record->meta = packet_vmshm_get_u16(ring->data + offset + 2U);
    record->size = size;
    return PACKET_VMSHM_OK;
}

/**
 * Consumes the record returned by the last packet_vmshm_ring_peek() with a release store of `read_index`.
 *
 * Consumer thread only.
 *
 * @param ring the view, non-null, from packet_vmshm_ring_at() on a region aligned to PACKET_VMSHM_ALIGN.
 * @param record the record returned by packet_vmshm_ring_peek().
 */
static inline void packet_vmshm_ring_consume(packet_vmshm_ring* ring, const packet_vmshm_record* record) {
    uint32_t read_index = __atomic_load_n(&ring->header->read_index, __ATOMIC_RELAXED);
    __atomic_store_n(&ring->header->read_index, read_index + record->size, __ATOMIC_RELEASE);
}

/**
 * Reads the ring's `dropped` counter.
 *
 * Any thread.
 *
 * @param ring the view, non-null, from packet_vmshm_ring_at() on a region aligned to PACKET_VMSHM_ALIGN.
 * @return the number of records refused so far (wraps at 2^32).
 */
static inline uint32_t packet_vmshm_ring_dropped(const packet_vmshm_ring* ring) {
    return __atomic_load_n(&ring->header->dropped, __ATOMIC_RELAXED);
}

/**
 * The address of a doorbell, for `emscripten_futex_wait`, `emscripten_futex_wake` and `Atomics.waitAsync`.
 *
 * @param base the start of the region, non-null and aligned to PACKET_VMSHM_ALIGN.
 * @param which the doorbell.
 * @return the address of the 32-bit counter.
 */
static inline uint32_t* packet_vmshm_doorbell_address(void* base, packet_vmshm_doorbell which) {
    packet_vmshm_header* header = PACKET_VMSHM_CAST(packet_vmshm_header*, base);
    return which == PACKET_VMSHM_DOORBELL_GUEST ? &header->guest_doorbell : &header->host_doorbell;
}

/**
 * Loads a doorbell with acquire semantics; call it before checking the rings and wait with the value it returned.
 *
 * Any thread.
 *
 * @param base the start of the region, non-null and aligned to PACKET_VMSHM_ALIGN.
 * @param which the doorbell.
 * @return the current counter.
 */
static inline uint32_t packet_vmshm_doorbell_load(void* base, packet_vmshm_doorbell which) {
    return __atomic_load_n(packet_vmshm_doorbell_address(base, which), __ATOMIC_ACQUIRE);
}

/**
 * Rings a doorbell: an atomic add of 1 with release semantics. The caller then wakes the waiters of the address.
 *
 * Any thread; call it after publishing to one or more rings of the direction.
 *
 * @param base the start of the region, non-null and aligned to PACKET_VMSHM_ALIGN.
 * @param which the doorbell.
 */
static inline void packet_vmshm_doorbell_ring(void* base, packet_vmshm_doorbell which) {
    (void)__atomic_add_fetch(packet_vmshm_doorbell_address(base, which), 1U, __ATOMIC_RELEASE);
}

#ifdef __cplusplus
}
#endif

#endif
