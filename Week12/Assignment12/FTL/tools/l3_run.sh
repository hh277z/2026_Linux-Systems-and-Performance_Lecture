#!/usr/bin/env bash
# l3_run.sh [name] [cycles] [active_s]: TV의 하루를 한 번 돌린다.
# 결과는 logs/l3/<name>/ (tvmaintd.log, summary.txt, c<N>-*.raw, c<N>-ui.csv)
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo TS="${TS:-}" bash "$0" "$@"; fi
source tools/params.sh
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
bash tools/tvday.sh "logs/l3/${1:-run}" "${2:-3}" "${3:-20}" "$L3_STB" "$L3_OTA" "$L3_EPG"
bash tools/emmc.sh down >/dev/null 2>&1
