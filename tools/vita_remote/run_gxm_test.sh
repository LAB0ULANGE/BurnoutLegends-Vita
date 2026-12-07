#!/bin/bash
# run_gxm_test.sh EBOOT OUTNAME [SECONDS]: the own-GXM test app (step 4) run in
# place of the game's eboot: back up ux0:app/BRNG00001/eboot.bin, install
# EBOOT, launch, wait SECONDS (25), pull ux0:data/burnout-gxmtest.log to
# out/remote/OUTNAME.log, put the backed-up eboot back.
W="/f/Burnout Legends/wt-perf-textures"; cd "$W" || exit 1
S=tools/vita_remote; F=ftp://192.168.1.21:1337
EB="$1"; OUT="$2"; WAIT=${3:-25}
mkdir -p out/remote/backup
timeout 20 python -I $S/vc.py "screen on" >/dev/null 2>&1
timeout 20 python -I $S/vc.py destroy >/dev/null 2>&1; sleep 8
curl -s -m 180 $F/ux0:/app/BRNG00001/eboot.bin -o out/remote/backup/eboot_session.bin || { echo "BACKUP FAILED"; exit 2; }
[ -s out/remote/backup/eboot_session.bin ] || { echo "BACKUP EMPTY"; exit 2; }
curl -s -Q "DELE ux0:/data/burnout-gxmtest.log" $F/ -o /dev/null
ok=0; for t in 1 2 3; do curl -sS --max-time 180 -T "$EB" $F/ux0:/app/BRNG00001/eboot.bin 2>/dev/null && { ok=1; break; }; timeout 20 python -I $S/vc.py destroy >/dev/null 2>&1; sleep 15; done
[ $ok = 1 ] || { echo "UPLOAD FAILED"; exit 2; }
timeout 20 python -I $S/vc.py "launch BRNG00001" >/dev/null 2>&1
sleep "$WAIT"
curl -s $F/ux0:/data/burnout-gxmtest.log > out/remote/$OUT.log
echo "log -> out/remote/$OUT.log ($(wc -l < out/remote/$OUT.log) lines)"
ok=0; for t in 1 2 3 4; do timeout 20 python -I $S/vc.py destroy >/dev/null 2>&1; sleep 10; curl -sS --max-time 180 -T out/remote/backup/eboot_session.bin $F/ux0:/app/BRNG00001/eboot.bin 2>/dev/null && { ok=1; break; }; done
curl -s -m 180 $F/ux0:/app/BRNG00001/eboot.bin -o out/remote/check_eboot.bin && cmp -s out/remote/check_eboot.bin out/remote/backup/eboot_session.bin && echo "EBOOT RESTORED" || echo "EBOOT RESTORE FAILED"
