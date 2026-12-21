# FLASH MAP — what this kit writes, and what it must never touch

NAND layout as Linux sees it on the unit.  Sizes are approximate (from `/proc/mtd`).  **mtd
indices are fixed; the `rootfs` / `rootfs_1` labels are not consistent between stock and the
mainline handoff DTB** — see the notes below.

| mtd | size | stock label(s) | what it is | this kit |
|---|---|---|---|---|
| 0 | 1.25 M | `0:SBL1` | signed, verified by PBL | **never** |
| 1 | 1.25 M | `0:MIBIB` | partition table | **never** |
| 2,3 | 1 M | `0:BOOTCONFIG`, `…1` | U-Boot A/B config | **never** |
| 4,5 | 2 M | `0:QSEE_1`, `0:QSEE` | TZ firmware (plaintext ELF on this unit) | **never** (read for RE only) |
| 6,7 | 1 M | `0:DEVCFG`, `…_1` | signed device config | **never** |
| 8,9 | 1 M | `0:CDT`, `…_1` | DDR config | **never** |
| **10** | 1.25 M | `0:APPSBLENV` | U-Boot env (`/etc/fw_env.config` → `0x0 0x40000 0x20000 0x2`) | appends `maxcpus=1` to `bootargs`; original saved in `/configs/bootargs.orig` |
| 11 | 2.75 M | `RI` | runtime info | untouched |
| 12,13 | 1.75 M | `0:APPSBL_1`, `0:APPSBL` | signed U-Boot A/B | **never** |
| 14 | 1.25 M | `0:ART` | wifi calibration | untouched |
| **15** | 32 M | `cfg` | UBI → volume `cfg`, mounted `/configs` | **written**: the hook, `rootkeep.sh`, `rootkeep.pw`, `sysupgrade.tgz`, `handoff.off/fired/ack/ack_seen`, logs; optional `odcpe.conf` |
| 16 | 32 M | `cfg_1` | UBI → `cfg_1` (A/B twin) | untouched |
| 17 | 512 K | `0:TRAINING` | DDR training | untouched |
| 18 | 100 M | active-A: `rootfs`; active-B: `rootfs_1` | UBI slot A: on active-A this is the **vendor's** firmware; on active-B (`AAP321NK_R_3.0`) this is **our** arm64 OpenWrt | see slot table below |
| 19 | 100 M | active-A: `rootfs_1`; active-B: `rootfs` | UBI slot B: on active-A this is **our** arm64 OpenWrt; on active-B this is the **vendor's** active firmware | see slot table below |
| 20 | 32 M | `log` | UBI → vendor logs / pstore | read for debugging |
| 21 | 12 M | `extfs` | spare | untouched |
| **22** | 171 M | `user_data` | UBI → mounted `/opt` | **written**: `/opt/iduhandoff/` (the kit) |
| 26…34 | — | `kernel`, `wifi_fw`, … | UBI sub-volumes exposed again as sub-devices | — |

## Which slot holds what

The mainline handoff DTB uses **fixed index labels**: `mtd18` = `rootfs`, `mtd19` = `rootfs_1`.
Stock instead labels the **active** slot `rootfs` and the inactive slot `rootfs_1`, so on an
active-slot-B unit (`AAP321NK_R_3.0`) the stock names are reversed relative to the DTB.

| unit layout | active stock slot | OpenWrt slot | DTB (`/opt/iduhandoff/owrt_mem.dtb`) | install argument |
|---|---|---|---|---|
| active-A (original bench) | A = mtd18 (stock `rootfs`) | **B = mtd19** (`ubi.mtd=rootfs_1`) | `kit/owrt_mem.dtb` | `B` |
| active-B (`AAP321NK_R_3.0`) | B = mtd19 (stock `rootfs`) | **A = mtd18** (`ubi.mtd=rootfs`) | `kit/owrt_mem.slotA.dtb` | `A` |

The OpenWrt slot carries UBI volumes `kernel` (extracted in INSTALL.md phase 1), `rootfs`
(squashfs, mounted through `ubiblock`), and `rootfs_data` (UBIFS persistent overlay).  The stock
slot carries the vendor firmware (`kernel`, `wifi_fw`, `bt_fw`, `ubi_rootfs`, `rootfs_data`); it
is read-only at most and is the untouched rollback path.

## Notes

* **Nothing signed is ever written.**  The only boot-visible change outside `/configs` and `/opt`
  is the `maxcpus=1` word in the U-Boot environment; with a redundant env (two copies, flag `0x2`)
  and the original value saved on the unit, this is recoverable even if power dies mid-write.
* `handoff.ack` lives in **mtd15**, not in mainline's overlay, because mainline formats its
  overlay with zstd and the vendor's kernel cannot read zstd UBIFS (see `docs/DESIGN.md` §5).
* The kit writes `/configs/rootkeep.pw` (mode 0600) only when `ROOTKEEP_PW` is supplied; it is a
  per-unit secret and must never be copied into the repo or backups shared outside the unit.
* To look inside any of these from the other side:
  `ubiattach -m <mtd>` → `mount -t ubifs ubiN:<volname>` (or `ubiN_0` by id) → **always `umount`
  and `ubidetach` afterwards**, and use `sync` before pulling power.
