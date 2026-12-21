#!/bin/sh
# Fire the hand-off once, by hand, from STOCK.  Same guarded sequence the hook uses; useful as
# the phase-1 test (it does not touch /configs/handoff.fired, so the hook's ack logic is unaffected).
#
#   ssh root@<unit-ip> 'sh /tmp/stock/fire-once.sh'
#
# On success this does not return: the TZ switches the calling core to AArch64 and mainline
# boots (~10 s).  If the SMC returns without taking over, the script reports the failure and
# leaves stock running.
K=/opt/iduhandoff
[ -x "$K/idu_guard" ] || { echo "kit missing in $K (idu_guard)" >&2; exit 1; }
for f in owrt_Image owrt_mem.dtb desc_blob.bin pty_owrt2.ko; do
	[ -e "$K/$f" ] || { echo "kit incomplete: $f" >&2; exit 1; }
done

echo "hand-off in 4 s - press Ctrl-C for stock"
sleep 4

# Park the secondaries - but ONLY if one is running (see stock/handoff.sh): a CPU_OFF'd core
# cannot be revived by mainline's AArch64 PSCI, so this costs SMP when it is needed at all.
PARKED=0
if [ "$(cat /sys/devices/system/cpu/online 2>/dev/null)" != "0" ]; then
	PARKED=1
	echo "parking secondaries (mainline will come up with one core)"
	for c in 1 2 3; do echo 0 > /sys/devices/system/cpu/cpu$c/online 2>/dev/null; done
	i=0; while [ "$(cat /sys/devices/system/cpu/online 2>/dev/null)" != "0" ] && [ $i -lt 24 ]; do sleep 0.5; i=$((i+1)); done
else
	echo "secondaries already in reset (maxcpus=1) - leaving them alone"
fi
echo "online cpus: $(cat /sys/devices/system/cpu/online)"; sleep 2

sync
echo "firing..."
if ! "$K/idu_guard" "$K"; then
	echo "hand-off did not take - staying in stock" >&2
	[ "$PARKED" = 1 ] && echo 1 > /sys/devices/system/cpu/cpu1/online 2>/dev/null
	exit 1
fi
echo "hand-off returned without taking over (stock continues)" >&2
[ "$PARKED" = 1 ] && echo 1 > /sys/devices/system/cpu/cpu1/online 2>/dev/null   # no hand-off: give the core back
exit 1
