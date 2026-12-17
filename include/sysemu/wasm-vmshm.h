/*
 * VmShm region of a wasm build: the shared memory between a VM and its host
 * page (see include/packet_vmshm.h for the layout).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Packet contributors
 */

#ifndef SYSEMU_WASM_VMSHM_H
#define SYSEMU_WASM_VMSHM_H

#include "net/net.h"

/**
 * wasm_vmshm_add_nic: register a netdev as NIC @nic of the region.
 * @nic: NIC index, 0 to 3; every index below the number of NICs must be used
 *       exactly once
 * @nc: the netdev
 * @errp: error out
 *
 * The region is allocated when every backend exists, in a machine-init-done
 * notifier that this function installs on its first call. Fails when @nic is
 * out of range or already used, and once the machine is ready. Called with the
 * BQL held.
 */
bool wasm_vmshm_add_nic(uint32_t nic, NetClientState *nc, Error **errp);

/**
 * wasm_vmshm_del_nic: detach NIC @nic (netdev cleanup).
 * @nic: NIC index
 *
 * The receive thread discards the frames of a detached NIC from then on.
 * Called with the BQL held.
 */
void wasm_vmshm_del_nic(uint32_t nic);

/**
 * wasm_vmshm_nic_transmit: write a guest frame to nic[@nic].tx.
 * @nic: NIC index
 * @buf: the frame
 * @size: its length
 *
 * A frame that does not fit, or is larger than 1522 bytes, is dropped and
 * counted by the ring. Otherwise the host doorbell is rung and its waiters
 * are woken. Called with the BQL held.
 */
void wasm_vmshm_nic_transmit(uint32_t nic, const uint8_t *buf, size_t size);

/**
 * wasm_vmshm_add_serial: register a chardev as the serial port of the region.
 * @chr: the chardev
 * @errp: error out
 *
 * There is one serial port per VM. Installs the machine-init-done notifier
 * like wasm_vmshm_add_nic, which needs at least one NIC to size the region.
 * Fails when a serial port is already registered, and once the machine is
 * ready. Called with the BQL held.
 */
bool wasm_vmshm_add_serial(Chardev *chr, Error **errp);

/**
 * wasm_vmshm_del_serial: detach the serial port (chardev finalize).
 *
 * The receive thread discards the serial.in records from then on. Called with
 * the BQL held.
 */
void wasm_vmshm_del_serial(void);

/**
 * wasm_vmshm_serial_write: write guest output to serial.out.
 * @buf: the bytes
 * @len: their number
 *
 * The bytes go out in records of at most 4096 bytes. A record the ring does
 * not take is dropped and counted by the ring. Otherwise the host doorbell is
 * rung and its waiters are woken once per call.
 */
void wasm_vmshm_serial_write(const uint8_t *buf, size_t len);

/**
 * wasm_vmshm_serial_kick: the frontend can take input again.
 *
 * Rings the guest doorbell if the receive thread stopped on a full frontend.
 * Called with the BQL held.
 */
void wasm_vmshm_serial_kick(void);

#endif /* SYSEMU_WASM_VMSHM_H */
