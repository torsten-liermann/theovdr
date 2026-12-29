#!/bin/sh
# Panikschutz: aktiviert panic=15 und ramoops (aus paniklog/panic.sh, RAM-Modus ohne Plattenschreibzugriff).
set -eu
umask 077
arm() {
    if [ "$(cat /proc/sys/kernel/panic)" != 15 ]; then echo 15 >/proc/sys/kernel/panic; fi
    test "$(cat /proc/sys/kernel/panic)" = 15
    case " $(cat /proc/cmdline) " in *' memmap=256K$384M '*) ;; *) return 1 ;; esac
    ok=0
    for d in /sys/firmware/memmap/*; do
        [ -r "$d/type" ] && [ "$(cat "$d/type")" = 'System RAM' ] || continue
        lo=$(cat "$d/start")
        hi=$(cat "$d/end")
        if [ "$((lo))" -le $((0x18000000)) ] && [ "$((hi))" -ge $((0x1803ffff)) ]; then ok=1; break; fi
    done
    test "$ok" = 1
    grep -qiE '^18000000-1803ffff : reserved$' /proc/iomem
    insmod /modules/reed_solomon.ko
    insmod /modules/ramoops.ko mem_address=0x18000000 mem_size=262144 record_size=262144 max_reason=1 console_size=0 pmsg_size=0 ftrace_size=0
    mount -t pstore -o nosuid,nodev,noexec pstore /sys/fs/pstore
    test "$(cat /sys/module/pstore/parameters/backend)" = ramoops
    : >/run/avg-ramoops
    echo 'Panik: Neustart in 15 Sekunden, Protokollpuffer 256 KiB bereit.'
}
save() {
    [ -s /sys/fs/pstore/dmesg-ramoops-0 ] || return 0
    grep -q ' /aufnahme .*rw,' /proc/mounts 2>/dev/null || return 0
    mkdir -p /aufnahme/.diagnose
    tail -c 262144 /sys/fs/pstore/dmesg-ramoops-0 >/aufnahme/.diagnose/letzte-panik.log.tmp
    sync
    mv -f /aufnahme/.diagnose/letzte-panik.log.tmp /aufnahme/.diagnose/letzte-panik.log
    sync
    if ! rm -f /sys/fs/pstore/dmesg-ramoops-0; then
        echo 'Panik: Warnung – pstore-Eintrag konnte nicht entfernt werden.' >&2
    fi
    echo 'Panik: vorheriges Panikprotokoll nach /aufnahme/.diagnose/letzte-panik.log gesichert.'
}

case "${1:-}" in
    arm) arm ;;
    save) save ;;
    *) exit 64 ;;
esac
