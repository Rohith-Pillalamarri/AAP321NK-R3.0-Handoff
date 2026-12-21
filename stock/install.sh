#!/bin/sh
# Install the AAP321NK cold-boot hand-off (stock half).
# Run ON THE UNIT as root while STOCK is running.  Idempotent.
#
#   UNIT=root@<unit-ip>
#   scp -O -r kit payload stock mainline "$UNIT":/tmp/    # from the host
#   ssh "$UNIT" 'sh /tmp/stock/install.sh /tmp [A|B]'
#
# The second argument (or SLOT=A|B) selects the slot that holds OpenWrt:
#   A -> kit/owrt_mem.slotA.dtb, ubi.mtd=rootfs   (mtd18 in the mainline DTB; active-B stock)
#   B -> kit/owrt_mem.dtb,       ubi.mtd=rootfs_1 (mtd19 in the mainline DTB; default/legacy)
# Without A|B the legacy behaviour is kept: whatever kit/owrt_mem.dtb contains is installed.
# The selected DTB's slot token is checked and written to /opt/iduhandoff/slot.
#
# The hand-off is left DISARMED: arm it only after the mainline half is installed
# (INSTALL.md phase 2 -> `rm /configs/handoff.off`).
set -eu
SRC=${1:-/tmp}
SLOT_ARG=${2:-${SLOT:-}}
K=/opt/iduhandoff
C=/configs

[ "$(id -u)" = 0 ] || { echo "error: run as root" >&2; exit 1; }
[ -f "$C/rootkeep.sh" ] || [ -d "$C" ] || { echo "error: $C not mounted - is this stock?" >&2; exit 1; }
grep -qi 'ipq5018\|AAP321NK' /proc/device-tree/model 2>/dev/null || \
	echo "note: /proc/device-tree/model does not look like an AAP321NK - continuing anyway"

# Select the hand-off DTB.  The mainline DTB always labels mtd18 "rootfs" and mtd19
# "rootfs_1"; stock's own /proc/mtd names depend on which slot is active, so never
# choose by stock's partition name.
SLOT_REQ=""
DTB_SRC="$SRC/kit/owrt_mem.dtb"
case "$SLOT_ARG" in
	"") ;;
	A|a|slotA|slot-a|slota)
		SLOT_REQ=A
		DTB_SRC="$SRC/kit/owrt_mem.slotA.dtb" ;;
	B|b|slotB|slot-b|slotb)
		SLOT_REQ=B
		DTB_SRC="$SRC/kit/owrt_mem.dtb" ;;
	*)
		echo "error: slot must be A or B (got '$SLOT_ARG')" >&2
		exit 1 ;;
esac
[ -e "$DTB_SRC" ] || { echo "error: selected hand-off DTB is missing: $DTB_SRC" >&2; exit 1; }

echo "== 1. kit -> $K"
mkdir -p "$K"
for f in idu_tool idu_guard owrt_Image desc_blob.bin pty_owrt2.ko; do
	src=""
	for d in "$SRC/kit" "$SRC/payload"; do	# pty_owrt2.ko lives in payload/, the rest in kit/
		if [ -e "$d/$f" ]; then src="$d/$f"; break; fi
	done
	if [ -n "$src" ]; then
		cp -f "$src" "$K/$f"
	elif [ ! -e "$K/$f" ]; then
		echo "   MISSING: $f (looked in \$SRC/kit and \$SRC/payload - copy it into $K manually)" >&2
	fi
done
cp -f "$DTB_SRC" "$K/owrt_mem.dtb"
rm -f "$K/owrt_mem.slotA.dtb"
cp -f "$SRC/stock/handoff.sh" "$K/handoff.sh"
chmod +x "$K/idu_tool" "$K/idu_guard" "$K/handoff.sh"
ls -l "$K"

# The hand-off DTB must be the MAINLINE tree.  A vendor-flavoured one (ess-switch / nss-dp nodes,
# no ethernet@) boots a kernel with NO Ethernet at all - no ipq5018-gmac-dwmac probe, PHY "failed
# to get and enable RX clock", and the unit comes up with only `lo`.
bad=""
grep -q 'ethernet@39c00000' "$K/owrt_mem.dtb" 2>/dev/null || bad="no mainline ethernet@ node"
grep -q 'ess-switch' "$K/owrt_mem.dtb" 2>/dev/null && bad="${bad:+$bad; }vendor ess-switch nodes"
grep -q 'power-blue' "$K/owrt_mem.dtb" 2>/dev/null || bad="${bad:+$bad; }missing LED-fix node power-blue"
grep -q 'power-red' "$K/owrt_mem.dtb" 2>/dev/null || bad="${bad:+$bad; }missing LED-fix node power-red"
grep -q 'power-ppp' "$K/owrt_mem.dtb" 2>/dev/null && bad="${bad:+$bad; }old LED node power-ppp (not LED-fixed)"
grep -q 'power-ephy' "$K/owrt_mem.dtb" 2>/dev/null && bad="${bad:+$bad; }old LED node power-ephy (not LED-fixed)"
if [ -n "$bad" ]; then
	echo "error: owrt_mem.dtb is NOT a mainline LED-fixed DTB ($bad)" >&2
	echo "       -> the hand-off would come up with NO Ethernet (only 'lo') or old LED names." >&2
	echo "       -> use the shipped kit/owrt_mem.slotA.dtb (slot A) or kit/owrt_mem.dtb (slot B)." >&2
	exit 1
fi

dtb_strings() {
	if command -v strings >/dev/null 2>&1; then strings -a "$1" 2>/dev/null
	else tr -c '[:print:]' '\n' < "$1" 2>/dev/null; fi
}
DTB_TOKEN=$(dtb_strings "$K/owrt_mem.dtb" | sed -n 's/.*ubi\.mtd=\(rootfs[_0-9]*\).*/\1/p' | head -1)
case "$DTB_TOKEN" in
	rootfs)   SLOT=A ;;
	rootfs_1) SLOT=B ;;
	*) echo "error: cannot read ubi.mtd=<slot> token from $K/owrt_mem.dtb" >&2; exit 1 ;;
esac
if [ -n "$SLOT_REQ" ] && [ "$SLOT_REQ" != "$SLOT" ]; then
	echo "error: requested slot $SLOT_REQ but the DTB token is '$DTB_TOKEN' (slot $SLOT)" >&2
	exit 1
fi
echo "$SLOT" > "$K/slot"
echo "   owrt_mem.dtb: mainline DTB, slot=$SLOT (ubi.mtd=$DTB_TOKEN, md5 $(md5sum "$K/owrt_mem.dtb" | cut -d' ' -f1))"

echo "== 2. stock-side launcher (/etc/rc.local + crontab)"
# /etc lives on a tmpfs overlay: these files only survive because rootkeep packages them into
# /configs/sysupgrade.tgz, which the vendor's restore_configs() unpacks at S00 of every boot.
mkdir -p /etc/crontabs
cat > /etc/rc.local <<'EOH'
#!/bin/sh
# Runs from /etc/init.d/done (S95).  /configs is mounted by now, /opt is not.
echo "[iduhandoff] rc.local RAN" > /dev/console
grep -qF rootkeep /etc/crontabs/root 2>/dev/null || echo '* * * * * /configs/rootkeep.sh' >> /etc/crontabs/root
[ -f /etc/init.d/cron ] && /etc/init.d/cron restart 2>/dev/null
if [ -f /configs/rootkeep.sh ]; then
	echo "[iduhandoff] /configs visible -> starting keeper" > /dev/console
	sh /configs/rootkeep.sh &
fi
(
	i=0
	while [ ! -f /opt/iduhandoff/handoff.sh ] && [ $i -lt 90 ]; do sleep 2; i=$((i+1)); done
	if [ -f /opt/iduhandoff/handoff.sh ]; then
		echo "[iduhandoff] running hook" > /dev/console
		sh /opt/iduhandoff/handoff.sh
	else
		echo "[iduhandoff] kit missing in /opt" > /dev/console
	fi
) &
exit 0
EOH
chmod +x /etc/rc.local
grep -qF rootkeep /etc/crontabs/root 2>/dev/null || echo '* * * * * /configs/rootkeep.sh' >> /etc/crontabs/root

echo "== 2b. root keeper (root + ssh on stock)"
# The keeper takes the stock root password from /configs/rootkeep.pw (0600); no default password
# is shipped.  Pass ROOTKEEP_PW via ssh stdin for this install (or keep an existing rootkeep.pw
# on the unit) - a local shell export is not forwarded by ssh.
if [ -r "$C/rootkeep.pw" ]; then
	have_pw=1
elif [ -n "${ROOTKEEP_PW:-}" ]; then
	have_pw=1
else
	have_pw=0
fi
if [ -f "$SRC/stock/rootkeep.sh" ]; then
	if [ "$have_pw" != 1 ]; then
		echo "error: no stock root password configured: supply ROOTKEEP_PW (no default is shipped)" >&2
		echo "       (an existing $C/rootkeep.pw is also accepted)" >&2
		exit 1
	fi
	cp -f "$SRC/stock/rootkeep.sh" "$C/rootkeep.sh"
	chmod +x "$C/rootkeep.sh" 2>/dev/null || chmod 600 "$C/rootkeep.sh"
	if [ -n "${ROOTKEEP_PW:-}" ]; then
		( umask 077; printf '%s\n' "$ROOTKEEP_PW" > "$C/rootkeep.pw" )
		chmod 600 "$C/rootkeep.pw"
		echo "   installed/updated: it reads the stock password from $C/rootkeep.pw (0600)"
	else
		echo "   keeper refreshed - existing $C/rootkeep.pw kept"
	fi
elif [ -f "$C/rootkeep.sh" ]; then
	echo "   keeper already present - leaving it alone"
else
	echo "   note: $SRC/stock/rootkeep.sh missing - root+ssh will not be re-applied each boot" >&2
fi

# The cron job invokes the keeper without exporting ROOTKEEP_PW; it reads /configs/rootkeep.pw.

echo "== 3. persistent tarball (atomic build, verified)"
# Rebuild it here even if a previous tarball exists: /etc/rc.local and the crontab were just
# rewritten above and rootkeep.sh only rebuilds the archive when it is missing/corrupt.
# Never leave a half-written sysupgrade.tgz behind: the vendor's restore does `tar -xzf ... && rm`
# and will neither notice nor clean a corrupt archive.
build_tgz() {
	list=""
	for f in etc/rc.local etc/crontabs/root etc/config/luci; do
		[ -e "/$f" ] && list="$list $f"
	done
	rm -f "$C/sysupgrade.tgz.new"
	( cd / && tar czf "$C/sysupgrade.tgz.new" $list ) || return 1
	tar tzf "$C/sysupgrade.tgz.new" >/dev/null 2>&1 || return 1
	mv "$C/sysupgrade.tgz.new" "$C/sysupgrade.tgz"
	echo "   tgz: $(wc -c < "$C/sysupgrade.tgz") bytes:$(tar tzf "$C/sysupgrade.tgz" | tr '\n' ' ')"
}
build_tgz || { echo "error: could not build $C/sysupgrade.tgz" >&2; exit 1; }
if [ -f "$C/rootkeep.sh" ]; then
	echo "   applying keeper once now"
	sh "$C/rootkeep.sh" >/dev/null 2>&1 || true
fi

echo "== 4. stock U-Boot bootargs: maxcpus=1"
# CPU1/CPU2 must never be brought up by the 32-bit kernel: an AArch32 CPU_OFF leaves them in a
# state the AArch64 PSCI in mainline cannot revive.  Left in reset, mainline brings them up fine.
# Do not append a ubi.mtd= token here: the active slot is selected by stock's own DTB/loader,
# and stock's rootfs partition names differ from the mainline DTB's labels.
cur=$(fw_printenv -n bootargs 2>/dev/null || fw_printenv bootargs 2>/dev/null | sed 's/^bootargs=//')
[ -n "$cur" ] || cur="console=ttyMSM0,115200n8"
[ -e "$C/bootargs.orig" ] || { echo "$cur" > "$C/bootargs.orig"; echo "   saved original -> $C/bootargs.orig"; }
case "$cur" in
	*maxcpus=1*) echo "   already set: $cur" ;;
	*) fw_setenv bootargs "$cur maxcpus=1" && echo "   set: $cur maxcpus=1" ;;
esac

echo "== 5. arm state + sync"
touch "$C/handoff.off"                       # disarmed until phase 2
rm -f "$C/handoff.fired"
echo 0 > "$C/handoff.ack_seen"
sync

echo
echo "Installed and DISARMED (slot $SLOT).  Kit hashes (compare with kit/ in the repo):"
md5sum "$K"/idu_tool "$K"/idu_guard "$K"/owrt_Image "$K"/owrt_mem.dtb "$K"/desc_blob.bin "$K"/pty_owrt2.ko 2>/dev/null | sed 's/^/   /'
echo
echo "Next:"
echo "  * phase 1 test ..... sh $SRC/stock/fire-once.sh"
echo "  * then in MAINLINE . sh $SRC/mainline/install.sh $SRC"
echo "  * then arm ......... rm $C/handoff.off"
