# AAP321NK active-slot-B cold-boot hand-off — install runbook (slot-A OpenWrt, `AAP321NK_R_3.0`)

**What this is.** How to bring the OpenWrt monitor-SMC hand-off up on an AAP321NK whose stock
firmware is active on **slot B** (tested on vendor firmware `AAP321NK_R_3.0`).  It is a thin
**delta on the packaged runbook** [`INSTALL.md`](../INSTALL.md) — read that for the full
mechanism; this file calls out what is different for active-slot-B units and adds the one step
`INSTALL.md` assumes you already did (flashing OpenWrt into the inactive slot).

`INSTALL.md` covers the original active-slot-A layout where OpenWrt lives in slot B.  On an
active-slot-B unit the roles are reversed: **stock keeps booting slot B, and OpenWrt goes into
slot A**.

---

## 0 — How an active-slot-B unit differs (READ FIRST)

| thing | active-slot-A layout | active-slot-B unit (e.g. `AAP321NK_R_3.0`) | consequence |
|---|---|---|---|
| Active boot slot | A | **B** | OpenWrt must go in the **inactive** slot = **A / `mtd18`** |
| Stock `/proc/mtd` labels | `mtd18 rootfs` (active), `mtd19 rootfs_1` | **`mtd18 rootfs_1`, `mtd19 rootfs`** (stock puts `rootfs` on the active slot) | mainline handoff DTB always labels `mtd18 rootfs`, `mtd19 rootfs_1`; select by **mtd index**, not stock label |
| Hand-off DTB bootargs | `ubi.mtd=rootfs_1 …` | **`ubi.mtd=rootfs …`** | shipped `kit/owrt_mem.slotA.dtb`; installer argument **`A`** |
| QSEE / TZ (mtd4) | reference | same service table (some builds only re-signed) | kit `idu_tool`/`desc_blob`/addresses are unchanged; no re-RE needed |
| Root shell | keeper installed | install/keep per-unit keeper | `ROOTKEEP_PW` is required; no default password is shipped |

**The rule that drives everything:** *stock keeps booting from the **active** slot; OpenWrt lives
in the **other** slot and is only ever mounted by the RAM hand-off kernel.*  On an active-slot-B
unit, OpenWrt goes in **slot A**, which also means the **active stock slot B is never touched**
and is your guaranteed rollback.

### Slot/label sanity check

Run this before flashing anything:

```sh
ssh "$UNIT" 'grep -E "mtd(18|19):" /proc/mtd'
# active-slot-B unit:  mtd18 ... "rootfs_1"   mtd19 ... "rootfs"
# active-slot-A unit:  mtd18 ... "rootfs"     mtd19 ... "rootfs_1"
```

Stock labels the **active** slot `rootfs`.  So on the active-slot-B unit the stock names are the
reverse of the mainline handoff DTB names (`mtd18 rootfs` / `mtd19 rootfs_1`).  `stock/install.sh`
selects the DTB by the **slot argument** and verifies the DTB's `ubi.mtd=` token, so pass `A`
for the unit in this runbook.

---

## 0.1 — Prereqs / what you need at the bench

* **Serial console** on the unit (`ttyMSM0`, 115200 8N1) — the test fire is only observable there.
* **Cold power control** — relay or a mains switch wired to *this* unit.
* **Root shell:** `UNIT=root@<unit-ip>` using the unit's stock credentials (provisioned via
  `ROOTKEEP_PW`/`/configs/rootkeep.pw`, or the owner's authorized key).  Verify:
  `ssh "$UNIT" 'id; uname -rm'` → `uid=0 … 5.4.213 armv7l`.
* **`scp` note:** stock has no sftp-server; the documented commands use `scp -O` (legacy
  protocol), which works.  If any `scp -O` fails, fall back to
  `tar c … | ssh "$UNIT" 'tar x -C /tmp'`.
* Host tools: `python3`, `dtc`/`fdtget`/`fdtput` (device-tree-compiler).
* **Backup:** keep a full partition dump of the unit before flashing anything.  Never publish or
  commit backups — they contain per-unit identity and credentials.

---

## 1 — Flash OpenWrt into the **inactive** slot A (`mtd18`)

Stock boots from active slot B, so `mtd18` is detached and safe to overwrite from the running
stock system.  **Back it up first**, then flash the factory image built for this board.

```sh
UNIT=root@<unit-ip>
IMG=/path/to/openwrt-qualcommax-ipq50xx-airtel_aap321nk-squashfs-factory.ubi
BACKUP_DIR=/path/to/private-unit-backup        # keep per-unit backups out of git/cloud shares

# 1a. confirm mtd18 is the inactive slot and NOT attached (must be detached to ubiformat)
ssh "$UNIT" 'grep -E "mtd(18|19):" /proc/mtd; echo ---; ls /sys/class/ubi/ 2>/dev/null'
#   active-slot-B unit: mtd19 is "rootfs" (running stock); mtd18 is "rootfs_1" (target)
ssh "$UNIT" 'for u in /sys/class/ubi/ubi[0-9]*; do [ -r "$u/mtd_num" ] && echo "$u -> mtd$(cat "$u/mtd_num")"; done'
#   if any ubiX maps to mtd18:   ssh "$UNIT" 'ubidetach -m 18'

# 1b. back up the stock slot-A rootfs before overwriting it (rollback insurance)
ssh "$UNIT" 'dd if=/dev/mtd18 bs=1M 2>/dev/null | gzip -1' > "$BACKUP_DIR/mtd18_slotA_stock.gz"
ls -l "$BACKUP_DIR/mtd18_slotA_stock.gz"       # tens of MB; keep private

# 1c. push the factory image and flash it into slot A
cat "$IMG" | ssh "$UNIT" 'cat > /tmp/factory.ubi'
ssh "$UNIT" 'command -v ubiformat || echo NO_UBIFORMAT'      # stock should have mtd-utils
ssh "$UNIT" 'ubiformat /dev/mtd18 -f /tmp/factory.ubi -y && echo FLASHED_OK'

# 1d. verify the 3-volume OpenWrt layout landed in slot A
ssh "$UNIT" 'ubidetach -m 18 2>/dev/null; ubiattach -m 18; ubinfo /dev/ubi0 -a | grep -E "Name|Present|Type"; ubidetach -m 18'
#   expect volumes: kernel (static), rootfs (static/squashfs), rootfs_data (dynamic)
```

> If `ubiformat` is missing on stock, boot the OpenWrt **initramfs** in RAM via U-Boot
> (`NOKIA >` → enter the bootloader using the unit's own bootloader password → `IPQ5018#` prompt;
> tftp the `…-initramfs-uImage.itb`, `bootm`) and run `ubiformat /dev/mtd18` from there.  Do
> **not** change `BOOTCONFIG`.

**Safety at this point:** the active slot is still B (stock), so a power cycle boots stock exactly
as before.  Slot A now holds OpenWrt but nothing boots it yet.

---

## 2 — Select the **slot-A** DTB and extract the matching kernel (on the host)

⚠ **The DTB must stay a MAINLINE, LED-fixed DTB.**  `kit/owrt_mem.dtb` (slot B) and
`kit/owrt_mem.slotA.dtb` (slot A) are the same 172-node mainline tree — both carry
`ethernet@39c00000`/`ethernet@39d00000` and the 448 MB `/memory`; they differ **only** in the
`/chosen/bootargs` token (`ubi.mtd=rootfs_1` vs `ubi.mtd=rootfs`).  Both carry the LED fix
(GPIO12 `power-blue`, GPIO10 `power-red`).  **Never rebuild the DTB from `kit/owrt_mem.dts`** —
that `.dts` is only a reference dump, and a recompiled/stale one brings the *vendor*
`ess-switch`/`nss-dp` nodes with it, after which the mainline kernel binds **no Ethernet at
all**: no `ipq5018-gmac-dwmac` probe, the PHY logs `failed to get and enable RX clock`, an
`mdio_…: deferred probe` line, and the unit comes up with `lo` only.  Patch the bootargs in the
*blob* instead (`fdtput`), which touches nothing else.

```sh
cd aap321nk-handoff

# 2a. check the shipped slot-A DTB (this IS the "bootargs edit" — prebuilt, byte-verified)
sh tools/make-dtb.sh check kit/owrt_mem.slotA.dtb
#   must print: slot rootfs ... ok and md5 2a24e6293995ad92ec5e603e4a326ea6
#   regenerate if ever needed from the slot-B blob: sh tools/make-dtb.sh slotA

# 2b. (nothing to rebuild — there is deliberately no dtc/dts step; see the warning above)
#     stock/install.sh /tmp A copies kit/owrt_mem.slotA.dtb to /opt/iduhandoff/owrt_mem.dtb
#     for you; do not overwrite the repo's slot-B kit/owrt_mem.dtb.

# 2c. extract the matching arm64 Image FROM slot A's kernel volume (kernel == rootfs build)
#     (set UNIT to the stock endpoint; see INSTALL.md Phase 1 for the full command)
ssh "$UNIT" 'M=18; D=$(ubiattach -m $M 2>&1 | sed -n "s/.*UBI device number \([0-9]*\).*/\1/p"); \
  [ -n "$D" ] || for u in /sys/class/ubi/ubi[0-9]*; do [ -r "$u/mtd_num" ] && [ "$(cat $u/mtd_num)" = "$M" ] && D=${u##*/ubi}; done; \
  V=""; for v in /sys/class/ubi/ubi${D}_*; do [ -r "$v/name" ] && [ "$(cat "$v/name")" = kernel ] && V=${v##*_}; done; \
  [ -n "$V" ] || { echo "no kernel volume on ubi$D"; exit 1; }; \
  dd if=/dev/ubi${D}_${V} of=/tmp/slotA_kvol.bin bs=4096 2>/dev/null; ls -l /tmp/slotA_kvol.bin'
scp -O "$UNIT":/tmp/slotA_kvol.bin /tmp/slotA_kvol.bin
python3 tools/extract-kernel.py /tmp/slotA_kvol.bin kit/owrt_Image
ls -l kit/owrt_Image           # arm64 Image (not committed; gitignored)

# 2d. sanity: all shipped artifacts match MANIFEST.md5
md5sum -c MANIFEST.md5
```

---

## 3 — Stock half (kit into `/opt`, hook, `maxcpus=1`) — leaves it **disarmed**

`stock/install.sh` is idempotent.  It selects the slot-A DTB, verifies its token, and installs
the root keeper from `ROOTKEEP_PW`; no default password is shipped.

```sh
cd aap321nk-handoff
UNIT=root@<unit-ip>
# Read the per-unit stock password locally (no echo) and pass it on stdin; ssh does not forward
# local environment variables by default.
read -rs ROOTKEEP_PW && export ROOTKEEP_PW

scp -O -r kit payload stock mainline "$UNIT":/tmp/
printf '%s\n' "$ROOTKEEP_PW" | ssh "$UNIT" 'IFS= read -r ROOTKEEP_PW; export ROOTKEEP_PW; sh /tmp/stock/install.sh /tmp A'
unset ROOTKEEP_PW
```

What it does:

* copies the kit to `/opt/iduhandoff`; copies `kit/owrt_mem.slotA.dtb` to
  `/opt/iduhandoff/owrt_mem.dtb`; writes `A` to `/opt/iduhandoff/slot`;
* installs/refreshes `/configs/rootkeep.sh` and stores the password in
  `/configs/rootkeep.pw` (mode 0600);
* writes `/etc/rc.local` + the crontab line and refreshes `/configs/sysupgrade.tgz`;
* **appends `maxcpus=1`** to the U-Boot `bootargs` (original saved to `/configs/bootargs.orig`);
  it does not add any `ubi.mtd=` token to the stock command line;
* creates `/configs/handoff.off` (disarmed).

Verify:

```sh
ssh "$UNIT" 'cat /opt/iduhandoff/slot; fw_printenv bootargs; ls -l /opt/iduhandoff; ls /configs/handoff.off && echo DISARMED_OK'
#   slot -> A
#   bootargs must end with " maxcpus=1" (this unit's base is "console=ttyMSM0,115200n8")
ssh "$UNIT" 'sh /tmp/stock/verify.sh'      # slot selection: A, DTB ok (slot-A, ubi.mtd=rootfs, md5 2a24e629…)
```

---

## 4 — Manual test fire (watch the serial console)

```sh
ssh "$UNIT" 'sh /tmp/stock/fire-once.sh'
```

On the **serial console** you want to see `idu_guard`'s staging/firing lines with
`[fire] verified Image … ok`, then:

```
[    0.000000] Booting Linux on physical CPU 0x0000000000
[    0.000000] Linux version 6.18.52 … aarch64 … Machine model: Airtel/Nokia AAP321NK
[    2.8] VFS: Mounted root (squashfs filesystem) …
[   4...] mount_root: switching to ubifs overlay
```

> **First-fire note:** if the *current* stock boot still had secondaries running (i.e. `maxcpus=1`
> was only just written to the U-Boot env), the fire parks CPU1 and mainline comes up with
> **one core** — expected.  The next cold stock boot uses `maxcpus=1`, and the fire after that
> brings both cores up.  Check with `cat /sys/devices/system/cpu/online` on the mainline side.

Then, after it settles, reach the mainline side (its address and root credentials come from the
OpenWrt image/overlay you flashed — set a strong root credential before relying on it) and check
`uname -m` → `aarch64`.  **Do not arm until this manual fire lands in mainline.**  If it drops
back to stock, see `docs/RECOVERY.md` and `/configs/handoff.log` (check staging/guard lines and
that `maxcpus=1` is in `bootargs`).

Watch for these failure signatures:

* `System is deadlocked on memory` → wrong DTB (must be the 448 MB one from §2).
* **boots with only `lo` — no `eth*`/`lan1`/`br-lan`** → vendor-flavoured DTB: the kernel never
  probes `ipq5018-gmac-dwmac`, the PHY logs `failed to get and enable RX clock`, and an
  `mdio_…: deferred probe` line appears.  Diagnose with `sh tools/make-dtb.sh check <dtb>` and
  fix by using the shipped `kit/owrt_mem.slotA.dtb` (never a recompiled one).
* panics with `no root=` / can't mount → wrong slot token; confirm
  `sh tools/make-dtb.sh check kit/owrt_mem.slotA.dtb` prints `slot rootfs`, and
  `sh stock/verify.sh` shows `slot selection: A`.
* mainline mounts but overlay changes vanish → `mount | grep overlay` must show the overlay
  backed by the target slot's `rootfs_data` volume; if the overlay volume is missing,
  `rootfs_data` didn't format (re-flash §1).
* `[guard]` abort / `[fire] VERIFY MISMATCH` → re-copy the kit from the host and retry; do not
  bypass `idu_guard`.

---

## 5 — Mainline half (the ack writer) — in the same mainline session

```sh
# use the mainline endpoint for $UNIT if it differs from the stock address
scp -O -r mainline "$UNIT":/tmp/
ssh "$UNIT" 'sh /tmp/mainline/install.sh /tmp'
#   -> handoff-ack: bumped to 1 ;  handoff.ack = 1
```

Installs `/etc/init.d/handoff-ack` (S00) into the persistent overlay; every mainline boot bumps
`/configs/handoff.ack`, which is the only proof the stock hook accepts to re-arm.

---

## 5.1 — The unit's ODCPE identity (do this before serving)

The flashed image ships **no** unit identity (`ODCPE_ENABLED=0` placeholder) — by design, so the
images stay publishable (see `INSTALL.md`).  This unit needs **its own** matched set (SN +
WAN/ctrl MACs + PPPoE user/credential) — never another unit's.  Put it on the vendor `cfg`
volume (mainline mounts it at `/mnt/cfg`; the loader reads that path first and also accepts
mainline's own overlay):

```sh
ssh "$UNIT" 'ubiattach -m 15 >/dev/null 2>&1; mkdir -p /mnt/cfg
  mount -t ubifs ubi1:cfg /mnt/cfg 2>/dev/null || mount -t ubifs ubi0:cfg /mnt/cfg'
ssh "$UNIT" 'cat > /mnt/cfg/odcpe.conf && chmod 600 /mnt/cfg/odcpe.conf' < identity/odcpe.conf
ssh "$UNIT" 'grep -E "^ODCPE_(ENABLED|SN|PPP_USER)=" /mnt/cfg/odcpe.conf; sync'
ssh "$UNIT" '/etc/init.d/odcpe-wan restart'                        # apply it now
```

Start from `identity/odcpe.local.conf.example` in this repo.  Keep the filled file **out of git**
(`identity/odcpe.conf` is gitignored) and out of every image.  It survives a rootfs reflash because
it lives on `cfg` (mtd15), not in the OpenWrt rootfs.

---

## 6 — Arm and verify a real cold cycle

```sh
# power-cycle back into stock first (still disarmed), then arm:
ssh "$UNIT" 'rm /configs/handoff.off && sync'
```

Now **cold-cut the power** and let it run untouched.  Stock (~60–70 s) → console shows
`[iduhandoff] … handing off to mainline …` → mainline.  On the next stock visit
`/configs/handoff.log` should read
`OK: last hand-off reached mainline (ack 1 > seen 0) - re-arming`.
Full state dump either side: `sh stock/verify.sh` (now slot-aware: it expects `slot selection: A`,
`owrt_mem.dtb` carrying `ubi.mtd=rootfs` with md5 `2a24e629…`, and the LED-fixed DTB).

Do **two** cold cycles to confirm the loop is self-sustaining (the ack counter keeps incrementing
untouched).

---

## Controls & rollback

| want | do |
|---|---|
| stay in stock | `touch /configs/handoff.off` (from stock, mainline, or failsafe); re-arm with `rm` |
| revert bootargs | `stock/uninstall.sh` restores `bootargs` from `/configs/bootargs.orig` |
| remove the kit | `stock/uninstall.sh --purge` then, in mainline, `mainline/uninstall.sh` |
| **full revert to bone-stock** | disarm, then reflash slot A from your private stock backup: `zcat "$BACKUP_DIR/mtd18_slotA_stock.gz" \| ssh "$UNIT" 'ubidetach -m 18 2>/dev/null; dd of=/dev/mtd18 bs=1M'` (active slot B stock was never touched, so even skipping this the box still cold-boots stock once disarmed) |

**Your safety net the whole way:** active slot **B** is untouched stock.  As long as you never
make slot A active (this runbook never touches `BOOTCONFIG`), a disarmed box always cold-boots the
original stock.

## Firmware/anti-rollback caveat

Keep the unit's own signed stock images and do not mix stock images from a different firmware
build or unit.  If this physical board's secure-boot anti-rollback state was ever advanced and a
different build is flashed, SBL/QSEE could reject the image at power-on.  Before starting, watch
the SBL/QSEE serial output on the first power-on for any `… authentication failed` / rollback
rejection; if you see it, stop and treat it as a fuse/secure-boot issue, not a flash problem.

---

### One-line summary

OpenWrt → **slot A (`mtd18`/mainline `rootfs`)** because stock is active on **B**; use
`kit/owrt_mem.slotA.dtb` and install with `stock/install.sh /tmp A`; stock's `/proc/mtd` labels are
reversed relative to the mainline DTB; QSEE hand-off, `idu_tool`, `desc_blob`, `idu_guard` and the
rest of the flow are unchanged; talk to the unit at `root@<unit-ip>`.
