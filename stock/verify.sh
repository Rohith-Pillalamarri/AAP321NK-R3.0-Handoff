#!/bin/sh
# Print the hand-off state.  Works on either side of the boot.
K=/opt/iduhandoff
C=/configs

echo "== side =="
echo "  $(uname -m) / $(uname -r)"
[ -r "$K/slot" ] && echo "  kit slot: $(cat "$K/slot" 2>/dev/null)"

if [ -d "$C" ] && [ -r /proc/mtd ]; then
	echo "== flags ($C) =="
	for f in handoff.off handoff.fired handoff.ack handoff.ack_seen; do
		if [ -e "$C/$f" ]; then
			printf '  %-18s %s\n' "$f" "$(cat "$C/$f" 2>/dev/null)"
		else
			printf '  %-18s (absent)\n' "$f"
		fi
	done
	[ -e "$C/handoff.off" ] && echo "  => DISARMED" || echo "  => ARMED (a cold boot will hand off)"
	[ -r "$C/rootkeep.pw" ] && echo "  rootkeep.pw        present (0600 password source for the stock keeper)" \
		|| echo "  rootkeep.pw        ABSENT (stock keeper will not set a root password)"
	echo "== stock bootargs =="
	echo "  $(fw_printenv bootargs 2>/dev/null)"
	[ -e "$C/bootargs.orig" ] && echo "  original: $(cat "$C/bootargs.orig")"
	echo "== persistent tarball =="
	if [ -s "$C/sysupgrade.tgz" ]; then
		echo "  $(wc -c < "$C/sysupgrade.tgz") bytes: $(tar tzf "$C/sysupgrade.tgz" 2>&1 | tr '\n' ' ')"
	else
		echo "  MISSING or empty (no /etc persistence: root+ssh and the hook will not come back)"
	fi
	echo "== handoff.log (tail) =="
	tail -8 "$C/handoff.log" 2>/dev/null | sed 's/^/  /'
fi

# Artifact hashes as shipped.  Rebuild something -> update the expectation here too (and
# MANIFEST.md5, and stock/install.sh's slot selection if a blob changes).
check() { # check <file> <md5>
	if [ ! -e "$1" ]; then printf '  %-14s MISSING\n' "${1##*/}"; return; fi
	got=$(md5sum "$1" | cut -d' ' -f1)
	if [ "$got" = "$2" ]; then printf '  %-14s ok\n' "${1##*/}"
	else printf '  %-14s MISMATCH got=%s want=%s\n' "${1##*/}" "$got" "$2"; fi
}

echo "== kit in $K =="
if [ -d "$K" ]; then
	check "$K/idu_tool"     88e3954177b6451ee5d3a6a6a8af78f3
	check "$K/idu_guard"    a627fc2bf0c10d4e42a2417f7fc51757
	# owrt_Image is per-unit by design (extracted from the slot you flashed), so it is NOT
	# hash-checked — verify it is an arm64 kernel Image instead (magic "ARM\x64" at offset 56).
	if [ -e "$K/owrt_Image" ]; then
		magic=$(dd if="$K/owrt_Image" bs=1 skip=56 count=4 2>/dev/null)
		if [ "$magic" = "ARMd" ]; then
			printf '  %-20s ok (arm64 Image %s B, md5 %s)\n' owrt_Image \
				"$(wc -c < "$K/owrt_Image")" "$(md5sum "$K/owrt_Image" | cut -c1-8)"
		else
			printf '  %-20s BAD: not an arm64 Image (magic=%s) - re-run the kernel extraction\n' owrt_Image "$magic"
		fi
	else
		printf '  %-20s MISSING (extract it from the target slot)\n' owrt_Image
	fi
	# The hand-off DTB must come from the MAINLINE tree.  A vendor-flavoured DTB (ess-switch /
	# nss-dp nodes, no ethernet@) boots a kernel with NO Ethernet at all — that is a trap we hit
	# for real (no ipq5018-gmac-dwmac probe, PHY "failed to get and enable RX clock", only `lo`).
	# It must also be the LED-fixed blob and match the selected slot token (mainline DTB labels:
	# slot A = mtd18 = rootfs; slot B = mtd19 = rootfs_1).
	dtbchk() { # dtbchk <dtb> <label> <expected ubi.mtd token> <expected md5>
		[ -e "$1" ] || return 0
		why=""
		grep -q 'ethernet@39c00000' "$1" 2>/dev/null || why="lacks the mainline ethernet@39c00000 node"
		grep -q 'ess-switch' "$1" 2>/dev/null && why="${why:+$why; }has vendor ess-switch nodes"
		grep -q 'power-blue' "$1" 2>/dev/null || why="${why:+$why; }lacks LED-fix node power-blue"
		grep -q 'power-red' "$1" 2>/dev/null || why="${why:+$why; }lacks LED-fix node power-red"
		grep -q 'power-ppp' "$1" 2>/dev/null && why="${why:+$why; }has old LED node power-ppp"
		if command -v strings >/dev/null 2>&1; then
			tok=$(strings -a "$1" 2>/dev/null | sed -n 's/.*ubi\.mtd=\(rootfs[_0-9]*\).*/\1/p' | head -1)
		else
			tok=$(tr -c '[:print:]' '\n' < "$1" 2>/dev/null | sed -n 's/.*ubi\.mtd=\(rootfs[_0-9]*\).*/\1/p' | head -1)
		fi
		[ "$tok" = "$3" ] || why="${why:+$why; }bootarg token '${tok:-?}' != '$3'"
		got=$(md5sum "$1" | cut -d' ' -f1)
		if [ -z "$why" ] && [ "$got" != "$4" ]; then
			why="md5 $got != shipped $4"
		fi
		if [ -z "$why" ]; then
			printf '  %-20s ok (mainline LED-fixed DTB, %s, ubi.mtd=%s, md5 %s)\n' \
				"${1##*/}" "$2" "$tok" "$got"
		else
			printf '  %-20s BAD (%s): %s\n' "${1##*/}" "$2" "$why"
			echo "      -> re-copy the shipped kit (or fix slot selection with stock/install.sh ... A|B)"
		fi
	}
	SLOT=""
	[ -r "$K/slot" ] && SLOT=$(tr -dc 'AB' < "$K/slot" 2>/dev/null | head -c1)
	case "$SLOT" in
		A) want_tok=rootfs;   want_md5=2a24e6293995ad92ec5e603e4a326ea6 ;;
		*) SLOT=B; want_tok=rootfs_1; want_md5=5beeb22c4fa76433116f94cbf91af5cf ;;
	esac
	echo "  slot selection: $SLOT (owrt_mem.dtb must carry ubi.mtd=$want_tok)"
	dtbchk "$K/owrt_mem.dtb" "slot-$SLOT" "$want_tok" "$want_md5"
	dtbchk "$K/owrt_mem.slotA.dtb" "slot-A" rootfs 2a24e6293995ad92ec5e603e4a326ea6
	check "$K/desc_blob.bin" 70efe97ba0dfd18960c73ca21f8ec72a
	check "$K/pty_owrt2.ko" 9e30e1e8efef6d12a54ad823a6ac00be
	check "$K/handoff.sh"   9dac9d90d46759fa39723b746fdc3b56
else
	echo "  $K not mounted (in mainline: ubiattach -m 22 then mount ubiN:user_data ...)"
fi

echo "== mainline ack service (visible in mainline) =="
if [ -x /etc/init.d/handoff-ack ]; then
	echo "  /etc/init.d/handoff-ack present; rc.d link: $(readlink /etc/rc.d/S00handoff-ack 2>/dev/null)"
else
	echo "  not installed here"
fi
dmesg 2>/dev/null | grep -i 'handoff-ack' | tail -2 | sed 's/^/  /'
