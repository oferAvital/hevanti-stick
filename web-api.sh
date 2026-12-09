#!/system/bin/sh
# Backend of the stick's home page. Called by "qmistick - webd" as: web-api.sh get|post <name>
# POST is only ever reached from the USB network (by default 192.168.0.x network, see STICK_USB_NET) - qmistick refuses it elsewhere.
# Never prints message text, codes or secrets.
export PATH=/sbin:/alp/usr/bin:/alp/bin:/alp/usr/sbin
. /sbin/stick-lib.sh
M=$1; N=$2
jesc() { sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' | tr -d '\001-\037'; }
bool() { [ "$1" = 1 ] && echo true || echo false; }

status() {
  NOW=$(date +%s); UP=$(cut -d. -f1 /proc/uptime)
  W=$(st_wcli status)
  WST=$(echo "$W" | sed -n 's/^wpa_state=//p')
  SSID=$(echo "$W" | sed -n 's/^ssid=//p' | jesc)
  WIP=$(ip -4 addr show wlan0 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -1)
  SIM=$(sed -n 's/^SIM=//p' /tmp/modem.txt 2>/dev/null | head -1)
  REG=$(sed -n 's/^REG=\([a-z_]*\).*/\1/p' /tmp/modem.txt 2>/dev/null | head -1)
  SIG=$(sed -n 's/.*SIGNAL_DBM=\(-\{0,1\}[0-9]*\).*/\1/p' /tmp/modem.txt 2>/dev/null | head -1)
  TUN=down
  read -r TS TT < /tmp/tunnel.state 2>/dev/null
  if [ "$TS" = c ] && [ -n "$TT" ] && [ $((NOW - TT)) -ge 15 ] && pidof ssh > /dev/null; then TUN=up; fi
  VIA=none
  case "$(ip route 2>/dev/null | grep '^default' | head -1)" in
    *wlan0*) VIA=wifi ;; *rmnet0*) VIA=cell ;;
  esac
  CNT=$(wc -l < /tmp/www/sms.log 2>/dev/null); CNT=${CNT:-0}
  LAST=$(tail -n 1 /tmp/www/sms.log 2>/dev/null | sed -n 's/.*"time":"\([0-9A-Za-z:+. -]\{1,40\}\)".*/\1/p')
  [ "$CNT" -gt 0 ] || LAST=""
  EX=0; st_extra_on && EX=1
  HOME_NAME=$(sed -n 's/^[[:space:]]*ssid="\(.*\)"/\1/p' $ST_BASE | head -1 | jesc)
  printf '{"now":%s,"uptime":%s,"wifi_state":"%s","ssid":"%s","wifi_ip":"%s","sim":"%s","reg":"%s","signal_dbm":"%s",' \
    "$NOW" "$UP" "$WST" "$SSID" "$WIP" "${SIM:-unknown}" "$REG" "$SIG"
  printf '"tunnel":"%s","via":"%s","sms_count":%s,"sms_last":"%s","extra":%s,"home":"%s","can_edit":%s,"saved":[' \
    "$TUN" "$VIA" "$CNT" "$LAST" "$(bool $EX)" "$HOME_NAME" "$(bool "$CLIENT_USB")"
  C=0
  while read -r H P; do
    [ -n "$H" ] || continue
    [ $C -gt 0 ] && printf ','
    printf '"%s"' "$(printf %s "$H" | xxd -r -p 2>/dev/null | jesc)"; C=$((C+1))
  done < /cache/stick-nets 2>/dev/null
  printf ']}\n'
}

# ---- changes (USB side only; double-checked here) ----
if [ "$M" = post ] && [ "$CLIENT_USB" != 1 ]; then echo '{"ok":false,"error":"usb-only"}'; exit 0; fi
[ "$M" = post ] && { exec 9> /tmp/stick.lock; flock 9 2>/dev/null; }

case "$M $N" in
  "get status") status ;;
  "post toggle")
    case "$F_on" in 1|0) ;; *) echo '{"ok":false,"error":"bad"}'; exit 0 ;; esac
    echo "EXTRA=$F_on" > /tmp/stick-settings.new
    st_persist /tmp/stick-settings.new stick-settings && ok=true || ok=false
    st_wifi_conf; st_wifi_reload
    echo "{\"ok\":$ok,\"extra\":$([ "$F_on" = 1 ] && echo true || echo false)}" ;;
  "post scan")
    st_extra_on || { echo '{"ok":false,"error":"off"}'; exit 0; }
    st_wcli scan > /dev/null; sleep 5
    st_wcli scan_results | awk -F'\t' '
      NR>1 && $5!="" { s=$5; sig=$3+0; sec=($4 ~ /WPA|WEP|RSN/)?1:0; if(!(s in b)||sig>b[s]){b[s]=sig;m[s]=sec} }
      END { n=0; printf "{\"ok\":true,\"list\":["; for(s in b){ g=s; gsub(/\\/,"\\\\",g); gsub(/"/,"\\\"",g);
            printf "%s{\"ssid\":\"%s\",\"signal\":%d,\"secure\":%d}", (n++?",":""), g, b[s], m[s] } print "]}" }' ;;
  "post add")
    st_extra_on || { echo '{"ok":false,"error":"off"}'; exit 0; }
    L=$(printf %s "$F_ssid" | wc -c)
    [ -n "$F_ssid" ] && [ "$L" -le 32 ] || { echo '{"ok":false,"error":"ssid"}'; exit 0; }
    PL=$(printf %s "$F_psk" | wc -c)
    if [ -n "$F_psk" ] && { [ "$PL" -lt 8 ] || [ "$PL" -gt 63 ]; }; then echo '{"ok":false,"error":"psk"}'; exit 0; fi
    [ "$(wc -l < /cache/stick-nets 2>/dev/null || echo 0)" -lt 20 ] || { echo '{"ok":false,"error":"full"}'; exit 0; }
    HEX=$(printf %s "$F_ssid" | xxd -p | tr -d '\n')
    if [ -z "$F_psk" ]; then PSK=-
    else PSK=$(printf %s "$F_psk" | chroot /alp /sbin/wpa_passphrase "$F_ssid" 2>/dev/null | sed -n 's/^[[:space:]]*psk=\([0-9a-f]\{64\}\)$/\1/p')
      [ -n "$PSK" ] || { echo '{"ok":false,"error":"psk"}'; exit 0; }
    fi
    { grep -v "^$HEX " /cache/stick-nets 2>/dev/null; echo "$HEX $PSK"; } > /tmp/stick-nets.new
    if st_persist /tmp/stick-nets.new stick-nets; then st_wifi_conf; st_wifi_reload; echo '{"ok":true}'; else echo '{"ok":false,"error":"write"}'; fi
    rm -f /tmp/stick-nets.new ;;
  "post del")
    HEX=$(printf %s "$F_ssid" | xxd -p | tr -d '\n')
    [ -n "$HEX" ] || { echo '{"ok":false,"error":"ssid"}'; exit 0; }
    { grep -v "^$HEX " /cache/stick-nets 2>/dev/null; } > /tmp/stick-nets.new
    if st_persist /tmp/stick-nets.new stick-nets; then st_wifi_conf; st_wifi_reload; echo '{"ok":true}'; else echo '{"ok":false,"error":"write"}'; fi
    rm -f /tmp/stick-nets.new ;;
  *) echo '{"ok":false,"error":"unknown"}' ;;
esac
