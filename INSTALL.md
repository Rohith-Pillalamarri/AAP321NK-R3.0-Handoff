# INSTALL — AAP321NK cold-boot hand-off

Two halves, both idempotent: the **stock half** (hook + kit) and the **mainline half** (the ack
writer).  The installer leaves the hand-off *disarmed*; you arm it at the end.

Throughout, `UNIT=root@<unit-ip>` is the unit's stock (or mainline) SSH endpoint — substitute the
address your unit actually uses.  The stock address and the mainline address may be different,
and addresses are not unique across Airtel units; never assume a default.  Stock root access is
provisioned with a per-unit `ROOTKEEP_PW`; mainline root access comes from your OpenWrt image or
overlay.  No default passwords are shipped in this repo.

> **Which slot?**  OpenWrt must live in the **inactive** slot while stock keeps booting the
> active one (`docs/INSTALL-slotA.md` covers the active-slot-B / `AAP321NK_R_3.0` case in full).
>
> | active stock slot | OpenWrt target slot | DTB | installer argument |
> |---|---|---|---|
> | **A** (original bench layout) | **B** = `mtd19`, mainline label `rootfs_1` | `kit/owrt_mem.dtb` (`ubi.mtd=rootfs_1`) | **`B`** |
> | **B** (`AAP321NK_R_3.0`) | **A** = `mtd18`, mainline label `rootfs` | `kit/owrt_mem.slotA.dtb` (`ubi.mtd=rootfs`) | **`A`** |
>
> Note the label trap: **stock's `/proc/mtd` puts `rootfs` on the active slot**, so on an
> active-slot-B unit stock shows `mtd18 rootfs_1` and `mtd19 rootfs`, while the mainline handoff
> DTB always labels `mtd18 rootfs` and `mtd19 rootfs_1`.  Determine the active slot by mtd
> index and pass the matching installer argument:
>
> ```sh
> ssh "$UNIT" 'grep -E "mtd(18|19):" /proc/mtd'
> # mtd18 rootfs   (active A) -> put OpenWrt in slot B (mtd19), install with ... B
> # mtd19 rootfs   (active B) -> put OpenWrt in slot A (mtd18), install with ... A
> ```

---

## Phase 0 — prerequisites

**On the unit**

| need | check |
|---|---|
| AAP321NK (Nokia, IPQ5018) with stock firmware intact | `uname -r` → `5.4.213`, `uname -m` → `armv7l` |
| root shell on stock | `ssh "$UNIT" 'id'` → `uid=0`; if not, install [`stock/rootkeep.sh`](stock/rootkeep.sh) first (see below) |
| our arm64 OpenWrt already flashed in the **inactive** slot | `ubiattach -m <target-mtd>; ubinfo /dev/ubiN -a` → volumes `kernel`, `rootfs`, `rootfs_data` |

The kit only *boots* OpenWrt; it does not flash it.  If the target slot's `rootfs` volume is not
there yet, complete the OpenWrt port/flash step first (see `docs/INSTALL-slotA.md` for the slot-A
procedure).  Never write the active stock slot.

**On the host**

```sh
python3 --version            # tools/extract-kernel.py
dtc --version                # fdtget/fdtput for tools/make-dtb.sh (device-tree-compiler)
```

**Power cycling.**  A cold power cycle is the test.  A USB/relay-switched socket is ideal; a
mains switch works the same.  Use your own relay control credentials — do not put them in git.

⚠️ **Addresses are not unique.**  Several Airtel units share default management ranges and the
home LAN may route you to the wrong one — always confirm you are on the unit's own link (compare
the neighbour table/MAC against the unit you intend to touch) before flashing or installing.

**Provisioning stock root manually** (only if `stock/install.sh` has not run yet): copy
`stock/rootkeep.sh` to `/configs/rootkeep.sh`, write the per-unit password to
`/configs/rootkeep.pw` with mode 0600 (never in git), and run the keeper once; or let
`stock/install.sh` do it in phase 2.  The keeper re-applies the password and SSH rules every
minute because the stock boot regenerates `/tmp/shadow`.

---

## Phase 1 — artifacts

The kernel Image is **not** shipped: extract it from the unit's own target-slot `kernel` volume
(or take the matching arm64 Image from your OpenWrt build).  Use the same slot that holds
OpenWrt: **mtd18 for slot A** (active-slot-B units such as `AAP321NK_R_3.0`) or **mtd19 for
slot B** (active-slot-A units).

```sh
# 1. dump the target slot's kernel volume (works from stock or mainline; reuses an existing attach)
#    set M=18 for slot A, M=19 for slot B
ssh "$UNIT" 'M=18; D=$(ubiattach -m $M 2>&1 | sed -n "s/.*UBI device number \([0-9]*\).*/\1/p"); \
  [ -n "$D" ] || for u in /sys/class/ubi/ubi[0-9]*; do [ -r "$u/mtd_num" ] && \
    [ "$(cat $u/mtd_num)" = "$M" ] && D=${u##*/ubi}; done; \
  echo "volumes on ubi$D:"; \
  V=""; for v in /sys/class/ubi/ubi${D}_*; do [ -r "$v/name" ] && [ "$(cat "$v/name")" = kernel ] && V=${v##*_}; done; \
  ls /sys/class/ubi/ubi${D}_*/name | while read v; do echo "  $v -> $(cat $v)"; done; \
  [ -n "$V" ] || { echo "no kernel volume on ubi$D"; exit 1; }; \
  dd if=/dev/ubi${D}_${V} of=/tmp/target_kvol.bin bs=4096 2>/dev/null; ls -l /tmp/target_kvol.bin'
scp -O "$UNIT":/tmp/target_kvol.bin /tmp/

# 2. pull the arm64 Image out of the FIT
python3 tools/extract-kernel.py /tmp/target_kvol.bin kit/owrt_Image

# 3. sanity check the shipped kit against the shipped hashes
md5sum -c MANIFEST.md5
```

`kit/owrt_Image` is gitignored; its hash depends on the OpenWrt build and on the slot you
extracted it from, so it is intentionally not listed in `MANIFEST.md5`.

---

## Phase 2 — stock half, and a test fire

```sh
# ssh does not forward local environment variables by default.  Read the per-unit stock
# password locally (no echo) and pass it to the remote installer on stdin, so it is neither
# committed nor visible in the remote process list:
SLOT=A    # A for active-slot-B units (R3.0, OpenWrt in slot A); B for active-slot-A units
read -rs ROOTKEEP_PW && export ROOTKEEP_PW
# (type the per-unit value at the prompt; do not use a default or reuse an old one)

scp -O -r kit payload stock mainline "$UNIT":/tmp/
printf '%s\n' "$ROOTKEEP_PW" | ssh "$UNIT" "IFS= read -r ROOTKEEP_PW; export ROOTKEEP_PW; sh /tmp/stock/install.sh /tmp $SLOT"
unset ROOTKEEP_PW
```

What the installer does:

* copies the kit to `/opt/iduhandoff` (`user_data`, mtd22);
* selects the DTB for the requested slot (`A` → `kit/owrt_mem.slotA.dtb`, `ubi.mtd=rootfs`;
  `B` → `kit/owrt_mem.dtb`, `ubi.mtd=rootfs_1`), checks that it is the mainline LED-fixed DTB and
  that its `ubi.mtd=` token matches the requested slot, and writes `/opt/iduhandoff/slot`;
* installs/refreshes the stock root keeper `/configs/rootkeep.sh`; it reads the per-unit stock
  password from `/configs/rootkeep.pw` (mode 0600, written from `ROOTKEEP_PW`).  If neither
  `ROOTKEEP_PW` nor an existing readable `/configs/rootkeep.pw` is present, the installer stops;
* writes the `/etc/rc.local` launcher, appends the keeper line to `/etc/crontabs/root`, and
  refreshes `/configs/sysupgrade.tgz` atomically (this is what makes `/etc` survive a boot — see
  `docs/DESIGN.md`);
* appends `maxcpus=1` to the U-Boot `bootargs` (recording the original in
  `/configs/bootargs.orig`).  It does **not** add a `ubi.mtd=` token to the stock `bootargs`:
  the active slot is selected by stock's own DTB/loader, and stock's partition labels differ
  from the mainline DTB's;
* leaves the hand-off **disarmed** (`/configs/handoff.off`).

Check the installed selection and state:

```sh
ssh "$UNIT" 'cat /opt/iduhandoff/slot; fw_printenv bootargs; ls /configs/handoff.off && echo DISARMED_OK'
# slot should print A (or B); bootargs should end with " maxcpus=1"
```

Fire it once by hand — this is the whole mechanism, minus rc.local:

```sh
ssh "$UNIT" 'sh /tmp/stock/fire-once.sh'
```

Expect the SSH session to die and, on the serial console:

```
hand-off in 4 s - press Ctrl-C for stock
secondaries already in reset (maxcpus=1) - leaving them alone
online cpus: 0
firing...
[guard] idu_guard start ...
[guard] target Image PA 0x44000000 ...
...
[fire] staged Image -> 0x44000000 ... bytes
[fire] verified Image ... ok
[fire] firing SMC via init_module (...) ...
[    0.000000] Booting Linux on physical CPU 0x0000000000
[    0.000000] Linux version 6.18.52 ... aarch64 ... Machine model: Airtel/Nokia AAP321NK
[    0.0...] CPU1: Booted secondary processor 0x0000000001
[    2....] VFS: Mounted root (squashfs filesystem) ...
[   4...] mount_root: switching to ubifs overlay
```

Then connect to the mainline side (its address/credentials depend on the flashed image; set a
strong root credential before relying on it remotely) and check `uname -m` → `aarch64`.

**If you land back in stock**, the TZ call did not take or `idu_guard` aborted: read the console
and `/configs/handoff.log`, check `[fire]`/`[guard]` lines and `docs/RECOVERY.md`.  Do not proceed
to arming until a manual fire works.

---

## Phase 3 — mainline half (do this in the same mainline session)

The mainline root is a different filesystem, so copy the mainline half again (use the mainline
address for `$UNIT` if it differs from stock):

```sh
scp -O -r mainline "$UNIT":/tmp/
ssh "$UNIT" 'sh /tmp/mainline/install.sh /tmp'
```

It installs `/etc/init.d/handoff-ack` + `S00` symlink, runs it once, and prints the counter it
read back:

```
handoff-ack: bumped to 1
  handoff.ack = 1
```

`/etc` here is the persistent overlay, so the service survives every future boot.  Each mainline
boot bumps `/configs/handoff.ack`; that bump is the only proof the stock hook accepts.

---

## Phase 3.5 — the unit's 5G WAN identity (per unit, optional)

The image ships **no** identity: the 5G WAN bring-up (Airtel ODU "ODCPE lock" + PPPoE) needs a
*matched set* — the account's PPPoE credentials plus the IDU SN/MACs that account is bound to —
and that is per-unit data, so it can never live in an image.  Without one, the daemon stays idle
and the WAN keeps its default configuration; the hand-off itself is unaffected.

```sh
cp identity/odcpe.local.conf.example identity/odcpe.conf   # gitignored
$EDITOR identity/odcpe.conf                                # fill in the matched set on your host
```

`mainline/install.sh` copies it to `/etc/odcpe/odcpe.local.conf` when it sees it.  The scripts
read the identity from the first of:

| # | path | notes |
|---|---|---|
| 1 | `$ODCPE_IDENTITY_FILE` | if the caller exports it |
| 2 | `/mnt/cfg/odcpe.conf` | the vendor **cfg** UBI volume — survives a rootfs reflash; also visible to stock |
| 3 | `/etc/odcpe/odcpe.local.conf` | mainline's persistent overlay — **wiped by a reflash** |

Put it at `/mnt/cfg/odcpe.conf` for a unit you intend to reflash:

```sh
scp -O identity/odcpe.conf "$UNIT":/tmp/
ssh "$UNIT" 'M=$(awk -F\" "\$2==\"cfg\"{sub(\"mtd\",\"\",\$1);sub(\":.*\",\"\",\$1);print \$1;exit}" /proc/mtd); \
  D=$(ubiattach -m $M 2>&1 | sed -n "s/.*UBI device number \([0-9]*\).*/\1/p"); mkdir -p /mnt/cfg; \
  mount -t ubifs ubi${D}:cfg /mnt/cfg && cp /tmp/odcpe.conf /mnt/cfg/odcpe.conf && chmod 600 /mnt/cfg/odcpe.conf && \
  sync && umount /mnt/cfg && ubidetach -d $D'
```

Then `/etc/init.d/odcpe-wan restart` (it re-applies the WAN config itself if the identity arrived
after first boot).  Log: `logread -e odcpe-wan`.

⚠️ Never commit a filled-in `identity/odcpe.conf`, and never build one into an image or a
`factory.ubi` — a flashed `.ubi` carrying a bench unit's identity puts that unit's account on
someone else's hardware.  Remove `/tmp/odcpe.conf` from the unit after copying.

---

## Phase 4 — arm it and verify a cold cycle

```sh
# back in stock (power cycle without the hook: hand-off is still disarmed)
ssh "$UNIT" 'rm /configs/handoff.off && sync && tail -3 /configs/handoff.log'
```

Now cut the power cold and let it run, hands off.  In stock you should see:

```
[iduhandoff] rc.local RAN
[iduhandoff] /configs visible -> starting keeper
[iduhandoff] running hook
iduhandoff: handing off to mainline in 4s (disarm: touch /configs/handoff.off)
iduhandoff: handing off to mainline arm64 OpenWrt...
```

and then mainline, as in phase 2.  After that boot, `/configs/handoff.log` on the next stock
visit should show the loop closing:

```
OK: last hand-off reached mainline (ack 1 > seen 0) - re-arming
```

Run `sh stock/verify.sh` on either side for a full state dump (flags, slot selection, hashes,
DTB token, log tail).

### Controls

| action | effect |
|---|---|
| any key during the 4 s window | disarms — best effort only: with stock up the vendor's console owner eats the input (works in failsafe/early boot) |
| `touch /configs/handoff.off` (either side) | disarm; later boots stay in stock |
| `rm /configs/handoff.off` | arm again |
| a fire that never reaches mainline | auto-disarm (no reset loop) |

### Uninstall

```sh
sh stock/uninstall.sh            # disarm, drop the launcher, restore bootargs
sh stock/uninstall.sh --purge    # …and delete /opt/iduhandoff
# then, in mainline:
sh mainline/uninstall.sh
```

---

## Troubleshooting

| symptom | cause / fix |
|---|---|
| cold boot lands in stock, `handoff.off` present | it disarmed — read `/configs/handoff.log` for the reason (a fire that never landed, or a pressed key) |
| cold boot lands in stock, no `[iduhandoff]` lines on the console | `/configs/sysupgrade.tgz` missing/corrupt, so `/etc/rc.local` was not restored → re-run `stock/install.sh` |
| hook runs but the box resets ~90 s later, `dmesg` has no `panic` | the TZ hang: fire failed; check staging hashes and that CPU1 was really offline |
| `[fire] VERIFY MISMATCH` / `MISMATCH` in the log | staging clobbered or truncated — re-copy the kit from the host; `idu_guard` should prevent self-clobber, check it is the shipped hash |
| `[guard] not enough free memory` or `[fire] ABORT: … child pages …` | `idu_guard` refused to stage into memory it could not protect; stop other stock load/reboot and retry, do not bypass the guard |
| `dtbchk BAD` / `bootarg token ... != ...` in `stock/verify.sh` | wrong DTB for the selected slot — re-run `stock/install.sh /tmp A` (active-slot-B) or `... B` (active-slot-A) |
| mainline panics on CPU1 (`bad PC value`) | `maxcpus=1` missing from the stock bootargs (`fw_printenv bootargs`) |
| mainline comes up with one CPU (`cpus: 0`) | something onlined CPU1 in stock before the fire; the hook had to park it, and an AArch32 `CPU_OFF` cannot be revived by AArch64 PSCI.  Leave CPU1 alone in stock |
| mainline: `System is deadlocked on memory` | DTB declares too little RAM — use the shipped `owrt_mem.dtb` / `owrt_mem.slotA.dtb` (448 MB) |
| mainline has no `root=` / drops to a panic | the DTB's `/chosen/bootargs` is wrong for the slot — use the matching shipped DTB (`rootfs` for slot A, `rootfs_1` for slot B) |
| `ssh: Connection refused` | you are talking to a different Airtel unit or the address changed between stock and mainline — check the neighbour table/MAC on your own link and the unit's LAN config |
| mainline booted but `/etc` changes vanish | overlay not mounted (`mount \| grep overlay`); the target slot's `rootfs_data` volume must be present |
| mainline: WAN stays unconfigured, `logread -e odcpe-wan` says *no identity configured* | expected on a fresh install — add the unit's identity (phase 3.5); afterwards `/etc/init.d/odcpe-wan restart` |
| mainline: `wan` is pppoe but never dials | no ODU lock: check `wanctrl` has the ODU-side lease (`ifstatus wanctrl`) and that the identity's MACs match the account's ODU |
