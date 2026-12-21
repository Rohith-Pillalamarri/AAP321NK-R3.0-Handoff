# PROVENANCE — what is original here, what is derived, what is not shipped

Written while reverse-engineering AAP321NK units (Nokia/Airtel IDU, IPQ5018, stock kernel 5.4.213
/ OpenWrt 19.07-SNAPSHOT `ipq50xx_32`).  Every claim in `docs/DESIGN.md` was measured on that
hardware; hashes below are the artifacts this repo ships.  This branch (`AAP321NK-R3.0`) adds
verification on vendor firmware `AAP321NK_R_3.0` (active slot B, OpenWrt in slot A) and the
hardening/LED fixes described in the README.

## Original work (GPL-2.0, this repo)

| artifact | md5 | notes |
|---|---|---|
| `kit/idu_tool.c` / `kit/idu_tool` | `88e3954177b6451ee5d3a6a6a8af78f3` | static ARM stager/firer helper, written for this job |
| `kit/idu_guard.c` / `kit/idu_guard` | source `948723414d43ea8bded43656ea0a4b05` / binary `a627fc2bf0c10d4e42a2417f7fc51757` | static ARM self-protecting staging wrapper: locks guard/canary RAM outside the destination ranges, forks a fresh child to stage + verify every byte + load the vehicle, restores `min_free_kbytes`/processes on failure.  Built by `tools/build.sh`. |
| `payload/pj_owrt2.s` / `.bin` | — / 164 B | cache-flush + SMC payload |
| `payload/exitnop.s` | — | 8-byte `mov r0,#0; bx lr` exit stub |
| `kit/desc_blob.bin` | `70efe97ba0dfd18960c73ca21f8ec72a` | 80-byte descriptor |
| `kit/owrt_mem.dtb` (slot B) / `owrt_mem.slotA.dtb` (slot A) | `5beeb22c4fa76433116f94cbf91af5cf` / `2a24e6293995ad92ec5e603e4a326ea6` | **mainline** LED-fixed DTBs — 172 nodes, `ethernet@39c00000`/`ethernet@39d00000`, 448 MB `/memory`, merged `/chosen/bootargs`; the two differ **only** in `ubi.mtd=rootfs_1` vs `ubi.mtd=rootfs`.  LEDs: GPIO12 `power-blue` (color 3 = blue:wan), GPIO10 `power-red` (color 1 = red:lan); GPIO13 green / GPIO30 white unchanged.  `kit/owrt_mem.dts` is a **reference dump** of the slot-B blob — never recompile it (a stale/vendor-flavoured `.dts` gave a kernel with **no Ethernet**).  Base pre-LED blobs were `25788e43…` (slot B) / `1bd363de…` (slot A); the LED correction patched 10 bytes in place in each blob. |
| `stock/handoff.sh` | `9dac9d90d46759fa39723b746fdc3b56` | the stock hook (slot-agnostic; calls `idu_guard`) |
| `stock/rootkeep.sh` | `800e2291fd249650fcecce87ff36f50f` | stock root/SSH keeper; password read from `/configs/rootkeep.pw` (no baked default) |
| `stock/install.sh`, `stock/fire-once.sh`, `stock/verify.sh`, `stock/uninstall.sh` | — | stock-side install/test/verify/uninstall helpers; installer selects slot A/B and checks the DTB token |
| `mainline/handoff-ack`, `mainline/install.sh`, `mainline/uninstall.sh` | — | ack writer and installer |
| `tools/*` | — | kernel extractor, splicer, DTB checker/patcher, console client, WiFi BDF fix |

The QSEE analysis (service table at file offset `0x86b2c`, handler `0x4ac26ef8`, the one-shot flag
at `0x4acb0e78`, descriptor semantics) is original reverse engineering of the unit's own
`mtd04_QSEE.bin`, which is **not** redistributed here.

## Derived from the unit (shipped, with caveats)

| artifact | what it is |
|---|---|
| `payload/pty_owrt2.ko` (4,092 B, `9e30e1e8efef6d12a54ad823a6ac00be`) | the unit's own vendor kernel module `ptyconsole.ko` with a 164-byte payload spliced into `init_module` and an 8-byte stub into `cleanup_module`.  It is **vendor binary code with our patch**, included because it is what actually runs.  Prefer rebuilding it from your own unit: `VEHICLE=/path/to/ptyconsole.ko tools/build.sh`, or `tools/splice-pty.py`. |
| `kit/owrt_Image` | **not shipped** (size, and the hash depends on the OpenWrt build and on which slot you extract it from).  It is the arm64 kernel built for the OpenWrt port on this unit, extracted from the target slot's `kernel` volume — see `INSTALL.md` phase 1.  Get it from your own flash or from your build of the port. |

Nothing else on the unit is redistributed: no vendor rootfs, no QSEE/APPSBL blobs, no firmware
images, no vendor config volumes, no per-unit identity/backup files.

## Third-party

* OpenWrt (GPL-2.0) — the mainline side is an OpenWrt build for this board; the port's DTS is
  derived from the vendor's device tree in the usual OpenWrt way.  Verified on `AAP321NK_R_3.0`
  with mainline OpenWrt 6.18.52 (`r0-106ddcc`) extracted from slot A.
* `tools/splice-pty.py` needs [pyelftools](https://github.com/eliben/pyelftools) (public domain /
  UPL) to run.
* U-Boot 2016.01 is referenced only as behaviour (how it calls `0x0200010F`, what it puts in the
  descriptor); no U-Boot code is included.

## Not affiliated

This is independent interoperability work on hardware the authors own.  Nokia, Airtel and Qualcomm
are trademarks of their owners; no vendor code or endorsement is implied.
