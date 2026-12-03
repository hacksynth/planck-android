#!/vendor/bin/sh
#
# Bring up Qualcomm SLPI remoteproc once /vendor/firmware is mounted and wait
# for /dev/fastrpc-sdsp before triggering hexagonrpcd-sdsp.
#

for rproc in /sys/class/remoteproc/remoteproc*; do
    if [ -f "$rproc/name" ] && [ "$(cat "$rproc/name")" = "slpi" ]; then
        state="$(cat "$rproc/state" 2>/dev/null)"
        if [ "$state" = "offline" ]; then
            echo start > "$rproc/state"
        fi
        break
    fi
done

tries=0
while [ ! -c /dev/fastrpc-sdsp ] && [ "$tries" -lt 50 ]; do
    sleep 0.2
    tries=$((tries + 1))
done

if [ -c /dev/fastrpc-sdsp ]; then
    setprop vendor.planck.slpi.ready 1
fi
