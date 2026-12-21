# AAP321NK-R3.0-Handoff — cold-boot mainline OpenWrt on a Nokia/Airtel AAP321NK IDU

The AAP321NK (Nokia, Airtel-branded 5G FWA indoor unit, Qualcomm IPQ5018) has fused secure boot:
SBL1 verifies QSEE/DEVCFG/APPSBL, U-Boot only autoboots the RSA-signed vendor image, and the
`kernel` UBI volume carries a second signature block for the rootfs.  There is no way to make the
signed chain boot a self-built kernel.

This kit sidesteps the chain instead of breaking it.  On a cold power cycle the **vendor's own
32-bit kernel** stages our arm64 kernel + DTB into RAM and calls the TrustZone *monitor boot*
service — the same service U-Boot uses for `bootm` — which switches the calling core to AArch64
and jumps in.  Nothing is flashed, nothing signed is modified, and one power cycle puts you back
in stock.

```
cold power cycle
   └─ PBL → SBL1 → U-Boot (signed, untouched) → vendor OpenWrt 19.07 / Linux 5.4.213   ~60 s
        └─ /etc/rc.local (restored from /configs/sysupgrade.tgz) → /opt/iduhandoff/handoff.sh
             ├─ check the ack counter / disarm flag, 4 s window, then park CPU1
             └─ idu_guard: lock free RAM outside the staging ranges, stage Image+DTB+descriptor,
                verify every byte, load the spliced vehicle → cache flush + SMC 0x0200010F
                  └─ TZ switches CPU0 to AArch64 → mainline OpenWrt (arm64)
```

## This branch — `AAP321NK-R3.0`

Adds support for units running vendor firmware **`AAP321NK_R_3.0`** and fixes the shipped kit so
the same repo works for both slot layouts:

* **Active-slot-B units (`AAP321NK_R_3.0`)**: stock boots **slot B**, so mainline OpenWrt is
  flashed into the inactive **slot A (`mtd18`)**.  Use `kit/owrt_mem.slotA.dtb`
  (`ubi.mtd=rootfs`) and install with `stock/install.sh /tmp A`.  **Stock slot B is never
  touched** and remains the rollback path.
* **Active-slot-A units (original bench layout)**: mainline OpenWrt lives in slot B (`mtd19`);
  `kit/owrt_mem.dtb` (`ubi.mtd=rootfs_1`) and `stock/install.sh /tmp B` remain the default
  legacy path.
* **`stock/install.sh`** now selects the slot explicitly (`A`/`B`, or `SLOT=A|B`), verifies the
  selected DTB's `ubi.mtd=` token, records it in `/opt/iduhandoff/slot`, and no longer appends a
  hard-coded `ubi.mtd=rootfs_1` to the stock U-Boot `bootargs`.
* **`kit/idu_guard` (+ `kit/idu_guard.c`)** is shipped and wired through `stock/install.sh`,
  `stock/handoff.sh`, `stock/fire-once.sh` and `stock/verify.sh`.  It protects the staging
  process from clobbering its own pages with the 13.8 MB Image write.
* **LED colours fixed in both DTBs**: GPIO12 is `power-blue` (`blue:wan`), GPIO10 is `power-red`
  (`red:lan`); GPIO13 `power-green` and GPIO30 `power-white` are unchanged.  The two DTBs are
  now distinct files again (slot B `5beeb22c…`, slot A `2a24e629…`) instead of duplicates.
* **`ROOTKEEP_PW` is required**: no default stock root password is shipped.  `stock/install.sh`
  stores the per-unit value in `/configs/rootkeep.pw` (mode 0600) on the unit.
* **Privacy/security scrub**: example IPs, default passwords, MACs/serials, personal paths and
  unit-specific backup references were removed from docs/scripts.  Use placeholders such as
  `root@<unit-ip>` and keep per-unit credentials/identities out of git.

### Slot and MTD label warning

Stock's `/proc/mtd` names are **reversed** relative to the mainline handoff DTB when stock is
active on slot B:

| mtd | mainline DTB label | stock label when slot B is active | R3.0 use |
|---|---|---|---|
| 18 | `rootfs` | `rootfs_1` | mainline OpenWrt (slot A), squashfs + overlay |
| 19 | `rootfs_1` | `rootfs` | untouched stock slot B |
| 15 | `cfg` | `cfg` | `/configs` shared hand-off state |
| 22 | `user_data` | `user_data` | `/opt/iduhandoff` kit |

Select by **mtd index and active slot**, not by the stock partition name alone.  The DTB's own
`/chosen/bootargs` token is what the handoff kernel follows (`ubi.mtd=rootfs` for slot A,
`ubi.mtd=rootfs_1` for slot B).

## Verified on `AAP321NK_R_3.0` (2026-12-21)

* **Kernel / userspace**: mainline OpenWrt arm64 **Linux 6.18.52** (`r0-106ddcc`), machine
  model `Airtel/Nokia AAP321NK`; both CPUs online (`cpus: 0-1`).
* **Root / persistence**: squashfs on the target slot + UBIFS `rootfs_data` as the persistent
  overlay (`mount_root: switching to ubifs overlay`); files survive cold power cycles.
* **Services**: `tun` module loaded with `/dev/net/tun`; Tailscale runs in kernel-TUN mode (it
  stays logged out until the unit's WAN/ODCPE identity is configured, which is per-unit and not
  part of this repo); LuCI listening on HTTP/HTTPS; LAN and both Wi-Fi radios up.
* **Hand-off loop**: `idu_guard` staged, verified and fired successfully on cold boot; the
  mainline `handoff-ack` service bumps `/configs/handoff.ack`, and the stock hook sees the bump
  and re-arms (`ack > seen`), so the loop is self-sustaining across cold power cycles.
* **LEDs**: correct stock colours after the DTB LED fix (`blue:wan` on GPIO12, `red:lan` on
  GPIO10).

Earlier bench bring-up (2026-09-22) established the same mechanism on the original slot-B
OpenWrt layout; see `docs/` for the design and measured timings.

## How it works

1. **Root on stock** (`stock/rootkeep.sh`) — the vendor firmware runs `/etc/rc.local`, and
   `/etc/init.d/startup` restores `/configs/sysupgrade.tgz` over `/` early in every boot, so a
   file in that tarball is a persistent hook.  `/configs` (`cfg`, mtd15) and `/opt`
   (`user_data`, mtd22) are the two writable volumes.
2. **The service already exists.** `mtd04_QSEE.bin` is a plaintext AArch64 ELF whose SCM service
   table maps `0x0200010F → {a1=0x12, nargs=4, handler}` — U-Boot's monitor boot.  It checks only
   the descriptor size (0x50) and a one-shot flag, *not* the caller's EL or boot stage, so it is
   callable from Linux EL1.
3. **The descriptor** is 80 bytes: `{u64 F0 = DTB address, 64 zero bytes, u64 F1 = Image entry}`.
   Swapped, the TZ reads the kernel as a DTB and floods `WARN: Access Violation`.
4. **Cache/CPU/IRQ state is the hard part** (see `docs/DESIGN.md`): the staged ranges must be
   cleaned+invalidated by MVA (the TZ runs with the MMU off), the other core must be parked and
   actually offline, and IRQs must be masked across the SMC.
5. **The vehicle** is the unit's own `ptyconsole.ko` with a 164-byte payload spliced into its
   init window (`tools/splice-pty.py`), so no compiler, module loader or dependency is needed
   from the (now clobbered) stock rootfs.
6. **`idu_guard` makes staging safe.** The Image write to physical `0x44000000` intentionally
   clobbers ~14 MB of live stock RAM.  `idu_guard` maps+locks guard/canary pages so the staging
   process itself cannot be allocated inside the destination ranges, then forks a fresh copy of
   itself to stage, verify every byte and `init_module()` the vehicle.  It also lowers/restores
   `min_free_kbytes` around the guarded operation and thaws the stock processes if firing fails.

Requirements, step-by-step install, and the arming procedure: **[INSTALL.md](INSTALL.md)**.
Active-slot-B (`AAP321NK_R_3.0` / slot-A OpenWrt) runbook: **[docs/INSTALL-slotA.md](docs/INSTALL-slotA.md)**.

## Layout

| path | what |
|---|---|
| `kit/` | staged artifacts: `idu_tool` (+ source), `idu_guard` (+ source), the 448 MB mainline DTBs — `owrt_mem.dtb` (slot B, `ubi.mtd=rootfs_1`) + `owrt_mem.slotA.dtb` (slot A, `ubi.mtd=rootfs`) + the `.dts` reference dump (`tools/make-dtb.sh` checks/patches them) — and `desc_blob.bin` |
| `payload/` | the ARM asm payload, the exit stub, and the spliced `pty_owrt2.ko` vehicle |
| `stock/` | run-on-the-unit: `install.sh`, `fire-once.sh`, `verify.sh`, `uninstall.sh`, `handoff.sh` (the hook), `rootkeep.sh` |
| `mainline/` | the arm64 half: `handoff-ack` (S00 ack writer) + `install.sh` |
| `tools/` | `extract-kernel.py` (UBI kernel volume → arm64 Image), `splice-pty.py`, `build.sh` (builds `idu_tool` + `idu_guard`), `make-dtb.sh`, `console.py`, `wifi-bdf-fix.sh` (restores full WiFi TX power — see `docs/WIFI-POWER-FIX.md`) |
| `docs/` | `OVERVIEW.md`, `TAKEOVER.md`, `DESIGN.md`, `FLASH-MAP.md`, `PROVENANCE.md`, `RECOVERY.md`, `WIFI-POWER-FIX.md`, `INSTALL-slotA.md` |

## Safety

* **Nothing signed is written.** The kit stages into RAM only; the U-Boot env change is one
  appended word (`maxcpus=1`) and `$C/bootargs.orig` records the original.  On R3.0 the active
  stock slot B is never written; OpenWrt lives in the inactive slot A.
* **Escape:** `touch /configs/handoff.off` — from stock, from mainline, or from the failsafe
  shell (`docs/RECOVERY.md`); later boots then stay in stock.  Re-arm with `rm`.  A keypress in
  the 4 s window also disarms, but only while the console is free: once stock is up the vendor's
  console owner consumes every byte (measured — `dd`/`read`/`cat` see 0 while the tty echoes), so
  treat the U-Boot prompt or the disarm flag as the way in.
* **Watchdog:** if a hand-off ever hangs the TZ, the box resets into stock and the hook
  auto-disarms on the next boot rather than looping.  See `docs/RECOVERY.md`.
* **Credentials:** no default passwords ship in this repo.  Stock root access is provisioned by
  `stock/install.sh` from `ROOTKEEP_PW` (stored on the unit as `/configs/rootkeep.pw`, 0600)
  and re-applied by `stock/rootkeep.sh`.  Mainline root access comes from your OpenWrt image or
  overlay; set a strong credential before putting a unit anywhere but a bench.  Never commit
  per-unit passwords, SSH keys, Tailscale state/accounts, SN/MAC sets, or `identity/odcpe.conf`.
* **Staging is guarded but destructive by design:** the Image overwrites ~14 MB of live stock
  RAM; `idu_guard` prevents the staging process itself from being hit, and the SMC follows within
  a second.  A busy stock userspace may still notice the clobber briefly.

## Caveats

* Built for this model and this stock firmware family (kernel `5.4.213`, OpenWrt 19.07-SNAPSHOT
  `ipq50xx_32`): the vehicle module, the mtd layout and the QSEE service table are all
  firmware-specific.  It is not a generic IPQ5018 trick.
* Stock still boots first for ~60 s; that is the price of leaving the signed chain intact.
* The auto-disarm path is logic-verified but has not been exercised by a real TZ hang.
* Both cores only come up if nothing onlined CPU1 in stock: a parked (AArch32 `CPU_OFF`) core
  cannot be revived by mainline's AArch64 PSCI.  The hook parks one only when it is actually
  running; `maxcpus=1` prevents that.
* On active-slot-B units, the stock `/proc/mtd` names and mainline DTB names disagree (see the
  table above).  Always pass the correct slot argument to `stock/install.sh` and confirm with
  `sh stock/verify.sh`.

## License / provenance

GPL-2.0 (`LICENSE`).  Every artifact here was produced by reverse-engineering this unit and
building OpenWrt for it; there is no vendor code except the deliberately patched `pty_owrt2.ko`
vehicle and the kernel Image extracted from the unit's own flash — see
[docs/PROVENANCE.md](docs/PROVENANCE.md).
