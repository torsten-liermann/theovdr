#!/bin/sh
# DHCP-/IPv4-Helfer (Multi-NIC-sicher, ohne Raten):
# - Verweigert Adressvergabe auf dem als NetCeiver erkannten Anschluss.
# - Prüft private RFC1918-Adressen, setzt IP/Route/DNS und WoL auf dem
#   nachgewiesenen Heimnetz-Anschluss (/run/net.lan, /run/avg.address).
# - Ein deconfig/nak auf einer ungenutzten Karte löscht niemals die aktive
#   Heimnetzadresse einer anderen Karte.
# - Synchronisiert SSH über /usr/bin/sshd-sync (IPv4 + IPv6-Link-Local).
set -eu

iface="${interface:-}"
[ -n "$iface" ] || exit 0

LOCK=/run/dhcp.lock
acquire_lock() {
    i=0
    while ! mkdir "$LOCK" 2>/dev/null; do
        if [ "$i" -ge 50 ]; then
            rmdir "$LOCK" 2>/dev/null || :
            mkdir "$LOCK" 2>/dev/null || exit 0
            break
        fi
        usleep 100000 2>/dev/null || sleep 0.1
        i=$((i + 1))
    done
}
release_lock() {
    rmdir "$LOCK" 2>/dev/null || :
}
acquire_lock
trap release_lock EXIT

addr_file=/run/avg.address
lan_file=/run/net.lan
nc_file=/run/net.nc

cur_lan=$(cat "$lan_file" 2>/dev/null || :)
cur_addr=$(cat "$addr_file" 2>/dev/null || :)
cur_nc=$(cat "$nc_file" 2>/dev/null || :)

withdraw_iface() {
    dev="$1"
    ip -4 addr flush dev "$dev" scope global 2>/dev/null || :
    if [ "$(cat "$lan_file" 2>/dev/null || :)" = "$dev" ]; then
        ip -4 route del default dev "$dev" 2>/dev/null || :
        rm -f "$addr_file" "$lan_file" /etc/resolv.conf /run/net.ntp
        /usr/bin/sshd-sync || :
    fi
}

case "${1:-}" in
    deconfig|nak)
        withdraw_iface "$iface"
        exit 0
        ;;
    bound|renew)
        ;;
    *)
        exit 0
        ;;
esac

# Niemals IPv4-Heimnetz auf dem nachgewiesenen NetCeiver-Anschluss einrichten
if [ -n "$cur_nc" ] && [ "$cur_nc" = "$iface" ]; then
    withdraw_iface "$iface"
    exit 0
fi

invalid() {
    withdraw_iface "$iface"
    exit 1
}

case "${ip-}" in
    10.*) min=8 ;;
    172.1[6-9].*|172.2[0-9].*|172.3[01].*) min=12 ;;
    192.168.*) min=16 ;;
    *) invalid ;;
esac
case "${mask-}" in [89]|[12][0-9]|30) ;; *) invalid ;; esac
[ "$mask" -ge "$min" ] || invalid

awk -v a="$ip" -v p="$mask" 'BEGIN{
    if(split(a,x,"[.]")!=4)exit 1
    for(i=1;i<=4;i++){
        if(x[i]!~/^[0-9]+$/ || x[i]>255 || (length(x[i])>1 && substr(x[i],1,1)=="0"))exit 1
        n=n*256+x[i]
    }
    z=1; for(i=p;i<32;i++)z*=2
    if(n%z==0 || n%z==z-1)exit 1
}' || invalid

# Falls bereits ein anderer gesunder Anschluss (Träger=1, nicht NetCeiver) eine gültige
# Heimnetzadresse hält, nicht zwischen zwei DHCP-Servern hin- und herspringen.
if [ -n "$cur_lan" ] && [ "$cur_lan" != "$iface" ]; then
    if [ "$cur_lan" != "$cur_nc" ] && [ "$(cat "/sys/class/net/$cur_lan/carrier" 2>/dev/null || echo 0)" = "1" ] && [ -n "$cur_addr" ] && ip -4 addr show dev "$cur_lan" 2>/dev/null | awk -v a="$cur_addr" '$1=="inet" && $2==a{f=1} END{exit !f}'; then
        ip -4 addr flush dev "$iface" scope global 2>/dev/null || :
        exit 0
    fi
    ip -4 route del default dev "$cur_lan" 2>/dev/null || :
    ip -4 addr flush dev "$cur_lan" scope global 2>/dev/null || :
fi

next="$ip/$mask"
if [ "$cur_lan" != "$iface" ] || [ "$cur_addr" != "$next" ] || ! ip -4 addr show dev "$iface" | awk -v a="$next" '$1=="inet" && $2==a{found=1} END{exit !found}'; then
    ip -4 addr flush dev "$iface" scope global 2>/dev/null || :
    ip -4 addr add "$next" dev "$iface" || exit 1
    (umask 022; printf '%s\n' "$next" >/run/addr.tmp && mv -f /run/addr.tmp "$addr_file") || {
        ip -4 addr del "$next" dev "$iface" 2>/dev/null || :
        exit 1
    }
    (umask 022; printf '%s\n' "$iface" >/run/lan.tmp && mv -f /run/lan.tmp "$lan_file")
fi

if [ -n "${router:-}" ] && [ "${router:-}" != "-" ]; then
    gw=${router%% *}
    ip -4 route replace default via "$gw" dev "$iface" 2>/dev/null || :
fi
if [ -n "${dns:-}" ] && [ "${dns:-}" != "-" ]; then
    (
        umask 022
        : >/etc/resolv.conf.tmp
        printf 'options timeout:2 attempts:2\n' >>/etc/resolv.conf.tmp
        for ns in $dns; do
            case "$ns" in
                *[!0-9a-fA-F.:]*|""|"-") continue ;;
            esac
            printf 'nameserver %s\n' "$ns" >>/etc/resolv.conf.tmp
        done
        mv -f /etc/resolv.conf.tmp /etc/resolv.conf
    ) 2>/dev/null || :
fi
if [ -n "${ntpsrv:-}" ] && [ "${ntpsrv:-}" != "-" ]; then
    (umask 022; printf '%s\n' "$ntpsrv" >/run/net.ntp.tmp && mv -f /run/net.ntp.tmp /run/net.ntp) 2>/dev/null || :
fi

/usr/sbin/ethtool -s "$iface" wol g 2>/dev/null || :
/usr/bin/sshd-sync || :

read -r up _ </proc/uptime 2>/dev/null || up="0.00"
msg="[$up] dhcp.sh: Heimnetz nachgewiesen auf $iface ($next gw=${router:--})"
printf '%s\n' "$msg" >>/run/log/boot.log 2>/dev/null || :
logger -t dhcp "$msg" 2>/dev/null || :
