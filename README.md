# ESP-IDF lwext4 SD-card demo

This ESP32-P4 demo connects lwext4 directly to ESP-IDF's sector-based SDMMC
API through `lwext4_port_sdmmc`, mounts a journaled ext filesystem, and
registers it with VFS at `/sd`. The direct adapter deliberately bypasses the
affected byte-addressed SDMMC `esp_blockdev` implementation in ESP-IDF v6.0;
see the component's [CAVEATS.md](components/esp_lwext4/doc/CAVEATS.md).

The application runs:

- sequential write, durable checkpoint, and verified read throughput;
- random 4 KiB durable-write and verified-read IOPS;
- an optional workload that creates and verifies depth-2 extent trees;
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
an ext filesystem compatible with the feature set selected under **lwext4
configuration**.

For a disposable card, the demo formatter currently creates an ext4 filesystem:

- `CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED` formats the **entire device**
  after any mount failure.
- `CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT` formats the **entire device** at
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

## Depth-2 extent regression

The optional extent-depth workload alternates 4 KiB appends between two files.
This prevents adjacent physical allocations from merging and, with the current
splitter, forces each file beyond an inline root and a single level of external
leaves. Enable:

```text
CONFIG_LWEXT4_FEATURE_SET_EXT4=y
CONFIG_LWEXT4_EXTENTS_MIT=y
CONFIG_LWEXT4_DEMO_RUN_EXTENT_DEPTH_TEST=y
CONFIG_LWEXT4_DEMO_EXTENT_DEPTH_BLOCKS=920
CONFIG_LWEXT4_DEMO_UNMOUNT_AFTER_TESTS=y
```

The demo writes, syncs, cleanly remounts and verifies both files, then leaves
them at:

```text
/sd/lwext4_demo/extent_depth_a.bin
/sd/lwext4_demo/extent_depth_b.bin
```

The firmware verifies file contents but does not inspect the private on-disk
tree depth. After the clean unmount, remove the card, keep it unmounted on the
host, replace `/dev/sdX` with the whole-card device, and run:

```sh
sudo debugfs -R 'dump_extents /lwext4_demo/extent_depth_a.bin' /dev/sdX
sudo debugfs -R 'dump_extents /lwext4_demo/extent_depth_b.bin' /dev/sdX
sudo e2fsck -f -n -v /dev/sdX
```

`debugfs` should show levels `0/2`, `1/2`, and `2/2`; `e2fsck` should include
two files in the depth-2 histogram bucket. With 920 one-block extents, e2fsck
may say that each tree "could be narrower". That is an optimization notice:
the current half-split policy produces four 170-entry leaves and one 240-entry
leaf, which could be repacked into three fuller leaves. It is not an allocation
or filesystem-integrity error.
