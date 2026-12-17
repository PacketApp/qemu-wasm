/*
 * Chardev "wasmring": a serial port of a wasm build connected to its host
 * page through the rings serial.in and serial.out of the VmShm region.
 *
 * -chardev wasmring,id=ser0 -serial chardev:ser0
 *
 * The backend has no QAPI kind: the class is found by its QOM type name when
 * the command line is parsed, so QMP chardev-add cannot create it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Packet contributors
 */

#include "qemu/osdep.h"
#include "chardev/char.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "sysemu/wasm-vmshm.h"

#define TYPE_CHARDEV_WASMRING "chardev-wasmring"

typedef struct WasmRingChardev {
    Chardev parent;
    bool registered;
} WasmRingChardev;

DECLARE_INSTANCE_CHECKER(WasmRingChardev, WASMRING_CHARDEV,
                         TYPE_CHARDEV_WASMRING)

static void wasmring_chr_open(Chardev *chr, ChardevBackend *backend,
                              bool *be_opened, Error **errp)
{
    WasmRingChardev *s = WASMRING_CHARDEV(chr);

    *be_opened = true;
    s->registered = wasm_vmshm_add_serial(chr, errp);
}

static int wasmring_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    /*
     * Always accept: output the ring cannot take is dropped and counted, so
     * the vCPU never waits for the page.
     */
    wasm_vmshm_serial_write(buf, len);
    return len;
}

static void wasmring_chr_accept_input(Chardev *chr)
{
    wasm_vmshm_serial_kick();
}

static void wasmring_chr_update_read_handler(Chardev *chr)
{
    wasm_vmshm_serial_kick();
}

static void wasmring_chr_finalize(Object *obj)
{
    WasmRingChardev *s = WASMRING_CHARDEV(obj);

    /* Also reached at exit (qemu_chr_cleanup) and for a failed open. */
    if (s->registered) {
        wasm_vmshm_del_serial();
    }
}

static void char_wasmring_class_init(ObjectClass *oc, void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->open = wasmring_chr_open;
    cc->chr_write = wasmring_chr_write;
    cc->chr_accept_input = wasmring_chr_accept_input;
    cc->chr_update_read_handler = wasmring_chr_update_read_handler;
}

static const TypeInfo char_wasmring_type_info = {
    .name = TYPE_CHARDEV_WASMRING,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(WasmRingChardev),
    .instance_finalize = wasmring_chr_finalize,
    .class_init = char_wasmring_class_init,
};

static void register_types(void)
{
    type_register_static(&char_wasmring_type_info);
}

type_init(register_types);
