# ESP-IDF lwext4 SD-card demo

This ESP32-P4 demo connects the native SDMMC driver to ESP-IDF's block-device
layer, wraps it with `lwext4_port_bdl`, mounts a journaled ext filesystem, and
registers it with VFS at `/sd`.

The application runs:

- sequential write, durable checkpoint, and verified read throughput;
- random 4 KiB durable-write and verified-read IOPS;
- deterministic create, rewrite, `pwrite`, append, truncate, rename, and unlink
  stress operations;
- full model verification after checkpoints and clean unmount/remount cycles.

All test files are confined to `/sd/lwext4_demo`. That directory is recursively
removed at the start of each run; other directories on the card are not
touched.

## Configure and run

The GPIO defaults are the ESP-IDF ESP32-P4 SDMMC defaults:

| Signal | GPIO |
| --- | ---: |
| CLK | 43 |
| CMD | 44 |
| D0 | 39 |
| D1 | 40 |
| D2 | 41 |
| D3 | 42 |

Adjust these values, bus width, card-detect/write-protect pins, test sizes, and
test counts under **lwext4 SD-card demo**:

```sh
idf.py set-target esp32p4
idf.py menuconfig
idf.py build flash monitor
```

The internal pull-ups are enabled only to aid board bring-up. Use the external
pull-ups required by the SD electrical specification.

## Formatting warning

Formatting is disabled by default in menuconfig. The card must already contain
an ext2/ext3 filesystem compatible with this lwext4 configuration.

For a disposable card:

- `CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED` formats the **entire device**
  as ext3 after any mount failure.
- `CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT` formats the **entire device** as ext3 at
  every boot without attempting to mount first, and is intended for measuring
  formatting speed. The boot log reports elapsed time, SD I/O totals, and the
  average write rate.

Both destroy the partition table and all data. The checked-in
`sdkconfig.defaults` currently enables `CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT`;
disable it before using the card for anything you want to keep.

The demo format profile defaults to 65,536 inodes and a 16 MiB journal.
These are configurable. They avoid lwext4's capacity-derived inode default,
which can require gigabytes of inode-table writes on a large card. Reducing
either value trades filesystem capacity for faster formatting; the inode count
limits the number of files and directories the filesystem can contain.

The benchmark and model buffers are allocated explicitly from PSRAM. Failure
to initialize or allocate PSRAM causes the demo to stop instead of silently
changing the memory under test.
