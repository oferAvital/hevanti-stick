#!/system/bin/sh
# SMS/tunnel stick - main supervisor (runs from init on every power-up).
# Brings up the cellular modem (rmtfs + PIL), keeps a QMI data call up on rmnet0 as a fallback,
# and keeps the reverse SOCKS tunnel to your server alive.
# SMS: every message is published on the local network, messages matching SMS_GW_MATCH can be
# forwarded by SMS through an XML SMS gateway, and all can be POSTed to SMS_FORWARD_URL.
# All site-specific values come from stick.conf (see stick.conf.example).

export PATH=/sbin:/alp/usr/bin:/alp/bin:/alp/usr/sbin
/sbin/busybox --install -s /sbin 2>/dev/null
LOG=/tmp/stick.log
log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> $LOG; echo "stick: $*" > /dev/kmsg; }

# ---- defaults; overridden by stick.conf (first found of /cache/stick.conf, /etc/stick.conf,
# stick.conf alongside this script) ----
APN=""                         # cellular APN; set it in stick.conf
APN_USER=""
APN_PASS=""
TUNNEL_HOST=""                 # SSH server that receives the reverse tunnel
TUNNEL_USER=tunnel
TUNNEL_PORT=22
TUNNEL_BIND_ADDR=""            # optional bind address on the server side of the reverse SOCKS port
TUNNEL_BIND_PORT=1081
DNS1=""                        # optional extra resolvers
DNS2=""
CHECK_IPS=""                   # space separated addresses pinged to test that a link really has internet
STICK_HOSTNAME=stick           # DHCP host name on WiFi
USB_PREFIX=192.168.0           # first three octets of the USB (RNDIS) network; the stick is <prefix>.1
SMS_FORWARD_URL=""             # where each SMS is POSTed as JSON; empty = keep messages on the modem
SMS_FORWARD_KEY_FILE=""        # optional file holding the Bearer key for SMS_FORWARD_URL
SMS_GW_MATCH=""                # grep -iE pattern on sender+text selecting messages to forward by SMS
SMS_GW_TO=""                   # phone number that receives those messages
SMS_GW_URL=""                  # XML SMS gateway endpoint; empty = SMS forwarding off
SMS_GW_USER=""
SMS_GW_KEY_FILE=""             # file holding the gateway's Bearer key
SMS_GW_SOURCE=""               # sender name/number shown on the forwarded SMS
mkdir -p /cache
if mount -t ext4 -o ro /dev/block/bootdevice/by-name/cache /cache 2>/dev/null || \
   mount -t ext4 -o ro $(ls -d /dev/block/platform/*/by-name)/cache /cache 2>/dev/null; then
  :
fi
for C in /cache/stick.conf /etc/stick.conf "$(dirname "$0")/stick.conf"; do
  [ -f "$C" ] && { . "$C"; log "loaded $C"; break; }
done
TUNNEL_BIND="${TUNNEL_BIND_ADDR:+$TUNNEL_BIND_ADDR:}$TUNNEL_BIND_PORT"
readkey() { [ -n "$1" ] && [ -f "$1" ] && tr -d '\r\n' < "$1"; }
SMS_FORWARD_KEY=$(readkey "$SMS_FORWARD_KEY_FILE")
SMS_GW_KEY=$(readkey "$SMS_GW_KEY_FILE")

. /sbin/stick-lib.sh
log "stick starting, kernel $(uname -r)"
echo 0 > /sys/fs/selinux/enforce 2>/dev/null
echo 0 > /proc/sys/net/ipv4/ip_forward 2>/dev/null   # the stick never routes between USB, WiFi and cellular

# ---- USB network (RNDIS next to adb; set up by init.rc): the stick is ${USB_PREFIX}.1 and hands the PC an
# address by DHCP WITHOUT router or DNS, so the PC's internet never goes through the stick ----
(
  i=0; IF=""
  while [ $i -lt 60 ]; do
    for n in rndis0 usb0; do [ -e /sys/class/net/$n ] && IF=$n; done
    [ -n "$IF" ] && break; sleep 1; i=$((i+1))
  done
  [ -n "$IF" ] || { log "usb net: no interface"; exit 0; }
  ip addr flush dev $IF 2>/dev/null; ip addr add ${USB_PREFIX}.1/24 dev $IF; ip link set $IF up
  log "usb net: $IF ${USB_PREFIX}.1/24"
  while true; do qmistick - dhcpd $IF ${USB_PREFIX}.1 >> /tmp/dhcpd.log 2>&1; sleep 3; done
) &

# ---- modem bring-up ----
BYNAME=$(ls -d /dev/block/platform/*/by-name)
mkdir -p /firmware
mount -t vfat -o ro,shortname=lower $BYNAME/modem /firmware || log "firmware mount failed"
echo -n /firmware/image > /sys/module/firmware_class/parameters/path
echo RELATED > /sys/bus/msm_subsys/devices/subsys2/restart_level 2>/dev/null

# -r: the modem's calibration partitions (modemst1/2, fsg) are served from a RAM copy and never
# written. The modem works normally; its own runtime changes are simply forgotten at power-off.
( while true; do rmtfs -r -P -o $BYNAME >> /tmp/rmtfs.log 2>&1; log "rmtfs exited, restarting"; sleep 2; done ) &
sleep 1
( sleep 2147483647 < /dev/subsys_modem ) &
log "modem PIL requested"

# ---- WiFi (home network first; independent of the cellular modem) ----
# The prima driver is a module built for this kernel. Order: NV + ini in place, hold
# /dev/wcnss_wlan open (loads the WiFi firmware), then insmod. The MAC address is derived
# from the eMMC serial (locally administered) so it is stable and unique per stick.
(
  mkdir -p /persist /lib/firmware/wlan/prima
  mount -o ro -t ext4 $BYNAME/persist /persist 2>/dev/null
  cp /persist/WCNSS_qcom_wlan_nv.bin /lib/firmware/wlan/prima/ 2>/dev/null || log "wifi: no NV file on /persist"
  SER=$(cat /sys/block/mmcblk0/device/serial 2>/dev/null | sed 's/^0x//')
  MAC=$(printf '02%s%s' "$(echo "$SER" | md5sum | cut -c1-2)" "$(printf '%08s' "$SER" | tr ' ' 0 | cut -c1-8)" | tr a-f A-F)
  printf 'Intf0MacAddress=%s\ngEnableImps=1\ngEnableBmps=1\nEND\n' "$MAC" > /lib/firmware/wlan/prima/WCNSS_qcom_cfg.ini
  ( sleep 2147483647 < /dev/wcnss_wlan ) &
  sleep 12
  insmod /lib/modules/wlan.ko || log "wifi: driver load failed"
  i=0; while [ ! -e /sys/class/net/wlan0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
  [ -e /sys/class/net/wlan0 ] || { log "wifi: no wlan0"; exit 0; }
  CONF=/alp/etc/wpa_supplicant.conf
  [ -f /cache/wpa_supplicant.conf ] && cp /cache/wpa_supplicant.conf $CONF
  # home network profiles stay the base; extra saved networks (page switch, default ON) are added with low priority
  cp $CONF $ST_BASE; st_wifi_conf
  ip link set wlan0 up
  log "wifi: up, mac $(cat /sys/class/net/wlan0/address)"
  ( while true; do
      chroot /alp /sbin/wpa_supplicant -i wlan0 -D nl80211 -c /etc/wpa_supplicant.conf >> /tmp/wpa.log 2>&1
      log "wifi: wpa_supplicant exited, restarting"; sleep 5
    done ) &
  # DHCP client stays running (renews the lease); its route gets a low metric = preferred.
  ( while true; do
      chroot /alp /sbin/udhcpc -f -i wlan0 -t 0 -T 5 -A 10 -x hostname:$STICK_HOSTNAME >> /tmp/dhcp.log 2>&1
      sleep 5
    done ) &
) &

i=0
while [ ! -e /dev/smdcntl0 ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
sleep 10
# The modem starts in low-power mode and the SIM application is only "detected": switch the
# radio on and activate the SIM, so it registers on the network (needed for SMS and data).
i=0
while [ $i -lt 10 ]; do
  qmistick /dev/smdcntl1 online >> $LOG 2>&1
  sleep 3
  qmistick /dev/smdcntl1 sim activate >> $LOG 2>&1
  qmistick /dev/smdcntl1 info 2>/dev/null | grep -q 'SIM=ready' && break
  qmistick /dev/smdcntl1 info 2>/dev/null | grep -q 'SIM=absent' && [ $i -ge 3 ] && break
  sleep 5; i=$((i+1))
done
# Without Android's RIL the modem's SMS route is "transfer only": an incoming SMS is handed to a
# listening program and never stored, so it is lost. Make every class "store and notify".
i=0
while [ $i -lt 5 ]; do
  qmistick /dev/smdcntl1 smsroute set > /tmp/smsroute.txt 2>&1 && grep -q 'SET_ROUTES=ok' /tmp/smsroute.txt && break
  sleep 3; i=$((i+1))
done
log "sms routes: $(tr '\n' ' ' < /tmp/smsroute.txt)"
log "modem: $(qmistick /dev/smdcntl0 info 2>&1 | tr '\n' ' ')"

# ---- tunnel supervisor ----
mkdir -p /alp/root/.ssh /alp/dev /alp/proc /alp/sys /alp/tmp
mount --bind /dev /alp/dev; mount --bind /proc /alp/proc; mount --bind /sys /alp/sys
chmod 600 /alp/root/.ssh/tunnel-key
(
  while true; do
    if [ -n "$TUNNEL_HOST" ] && ip route | grep -q '^default'; then
      log "tunnel connecting to $TUNNEL_HOST ($TUNNEL_BIND)"
      echo "c $(date +%s)" > /tmp/tunnel.state
      chroot /alp /usr/bin/ssh -N -R $TUNNEL_BIND -i /root/.ssh/tunnel-key \
        -o ServerAliveInterval=30 -o ServerAliveCountMax=3 -o ExitOnForwardFailure=yes -o ConnectTimeout=20 \
        -p $TUNNEL_PORT -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes -o BatchMode=yes \
        $TUNNEL_USER@$TUNNEL_HOST >> /tmp/tunnel.log 2>&1
      echo d > /tmp/tunnel.state
      log "tunnel disconnected"
    fi
    sleep 10
  done
) &

awget() { chroot /alp /usr/bin/env PATH=/usr/bin:/bin:/usr/sbin:/sbin wget "$@"; }

# ---- clock (needed for https certificates); the stick has no battery-backed clock ----
( while true; do
    chroot /alp /usr/bin/env PATH=/usr/bin:/bin:/usr/sbin:/sbin ntpd -q -n -p pool.ntp.org -p time.google.com       > /dev/null 2>&1 && { [ -n "$CLOCK_OK" ] || log "clock set from the internet"; CLOCK_OK=1; sleep 21600; } || sleep 30
  done ) &

# ---- local-network page: http://<stick>:8080/sms.log (new messages, one JSON per line) ----
mkdir -p /tmp/www
: > /tmp/www/sms.log
( while true; do qmistick - serve 8080 /tmp/www >> /tmp/serve.log 2>&1; sleep 5; done ) &

# ---- home page: http://<USB_PREFIX>.1/ (USB) and http://<wifi ip>/ (home network), port 80.
# Read-only from WiFi; changes (WiFi switch, networks) are accepted only from the USB side. ----
( while true; do STICK_USB_NET=$USB_PREFIX qmistick - webd 80 /web /sbin/web-api.sh >> /tmp/web.log 2>&1; sleep 3; done ) &
# modem state for the page (the only periodic reader besides the data supervisor)
( while true; do qmistick /dev/smdcntl0 info > /tmp/modem.new 2>/dev/null && mv /tmp/modem.new /tmp/modem.txt; sleep 30; done ) &

# ---- SMS forwarder ----
# Every incoming SMS stays in the modem's memory until the hub on the server accepted it (HTTP 2xx);
# only then it is deleted from the modem. So nothing is lost while the network or the hub is down.
# Each SMS is sent as one JSON object: {"stick":IMEI,"type","from","time","text","part"?,"pdu"}.
IMEI=$(qmistick /dev/smdcntl1 info 2>/dev/null | sed -n 's/^IMEI=//p')
sendgw() {   # $1 = message JSON line; sends its text as an SMS to SMS_GW_TO
  echo "$1" | qmistick - xmltext > /tmp/fwd.txt || return 1
  { printf '<?xml version="1.0" encoding="UTF-8"?>
<sms><user><username>%s</username></user>' "$SMS_GW_USER"
    printf '<source>%s</source><destinations><phone>%s</phone></destinations><message>' "$SMS_GW_SOURCE" "$SMS_GW_TO"
    cat /tmp/fwd.txt; printf '</message></sms>
'; } > /alp/tmp/fwd.xml
  awget -q -T 30 -O /tmp/fwd.resp --header "Content-Type: application/xml; charset=utf-8"     --header "Authorization: Bearer $SMS_GW_KEY" --post-file /tmp/fwd.xml "$SMS_GW_URL" 2>>/tmp/sms.err || return 1
  cp /alp/tmp/fwd.resp /tmp/fwd.last 2>/dev/null
  grep -q '<status>0</status>' /alp/tmp/fwd.resp
}
(
  while true; do
    qmistick /dev/smdcntl1 smslist > /tmp/sms.list 2>/dev/null
    while read -r ST IDX TAG JSON; do
      [ -n "$JSON" ] || continue
      if ! grep -qF "$JSON" /tmp/sms.seen 2>/dev/null; then
        echo "$JSON" >> /tmp/sms.seen
        echo "$JSON" | sed "s/^{/{\"stick\":\"$IMEI\",/" >> /tmp/www/sms.log
        log "sms received: $JSON"
      fi
      # tag 1 = not handled yet. A matching message is marked handled only after the gateway accepted it,
      # so it survives restarts and is retried; other messages are marked at once.
      if [ "$TAG" = 1 ]; then
        GWM=0; [ -n "$SMS_GW_MATCH" ] && GWM=$(echo "$JSON" | grep -ciE "$SMS_GW_MATCH")   # pdu is hex, so only sender/text can match
        if [ "$GWM" != 0 ] && [ -n "$SMS_GW_URL" ] && [ -n "$SMS_GW_USER" ] && [ -n "$SMS_GW_KEY" ]; then
          if sendgw "$JSON"; then
            qmistick /dev/smdcntl1 smsmark $ST $IDX; log "sms forwarded by the gateway ($ST/$IDX)"
          else
            log "gateway forward failed, will retry ($ST/$IDX): $(head -c 200 /alp/tmp/fwd.resp 2>/dev/null)"
          fi
        elif [ "$GWM" = 0 ]; then
          qmistick /dev/smdcntl1 smsmark $ST $IDX
        fi
      fi
      [ -n "$SMS_FORWARD_URL" ] || continue
      [ "$TAG" = 1 ] && [ "$GWM" != 0 ] && [ -n "$SMS_GW_URL" ] && [ -n "$SMS_GW_USER" ] && continue   # forward to phone first
      echo "$JSON" | sed "s/^{/{\"stick\":\"$IMEI\",/" > /alp/tmp/hub.json
      AUTH="X-Stick: $IMEI"
      [ -n "$SMS_FORWARD_KEY" ] && AUTH="Authorization: Bearer $SMS_FORWARD_KEY"
      if awget -q -T 20 -O /dev/null --header "Content-Type: application/json" --header "$AUTH"            --post-file /tmp/hub.json "$SMS_FORWARD_URL" 2>>/tmp/sms.err; then
        qmistick /dev/smdcntl1 smsdel $ST $IDX && log "sms delivered to hub and removed from modem ($ST/$IDX)"
      else
        log "sms hub not reachable, will retry ($ST/$IDX)"
      fi
    done < /tmp/sms.list
    sleep 15
  done
) &

# ---- data connection supervisor ----
# WiFi is preferred. Cellular is tried only while WiFi has no working internet, and a held
# cellular call is restarted only after 3 failed checks in a row (no churn on one lost ping).
HOLD_PID=""
FAILS=0
# give WiFi a head start: cellular is only the fallback
i=0; while [ $i -lt 20 ] && ! ip -4 addr show wlan0 2>/dev/null | grep -q inet; do sleep 3; i=$((i+1)); done
# WiFi gateway: from the wlan0 default route, else the last one seen (same subnet), else x.x.x.1
wifi_gw() {
  WIP=$(ip -4 addr show wlan0 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -n 1)
  [ -n "$WIP" ] || return 1
  WGW=$(ip route show dev wlan0 2>/dev/null | sed -n 's/^default via \([0-9.]*\).*/\1/p' | head -n 1)
  if [ -n "$WGW" ]; then echo "$WGW" > /tmp/wifi.gw
  else
    WGW=$(cat /tmp/wifi.gw 2>/dev/null)
    [ -n "$WGW" ] && [ "${WGW%.*}" = "${WIP%.*}" ] || WGW="${WIP%.*}.1"
  fi
  return 0
}
# WiFi is usable = wlan0 has an IPv4 address and a gateway, the gateway answers through wlan0 and
# the internet answers through wlan0 (tested with temporary host routes, so the default route is
# not touched; this also works while the default route is on rmnet0 or was lost with the link).
wifi_ok() {
  wifi_gw || return 1
  ip route replace $WGW dev wlan0 2>/dev/null
  ping -c 1 -W 3 -I wlan0 $WGW > /dev/null 2>&1 || return 1
  [ -n "$CHECK_IPS" ] || return 0
  R=1
  for H in $CHECK_IPS; do
    ip route replace $H via $WGW dev wlan0 2>/dev/null
    ping -c 1 -W 4 -I wlan0 $H > /dev/null 2>&1 && R=0
    ip route del $H via $WGW dev wlan0 2>/dev/null
    [ $R = 0 ] && break
  done
  return $R
}
# resolv.conf: the given resolvers first, then DNS1/DNS2 from stick.conf if set
write_dns() {
  { for N in "$@" "$DNS1" "$DNS2"; do [ -n "$N" ] && echo "nameserver $N"; done; } > /alp/etc/resolv.conf
}
# cellular link works = one of CHECK_IPS answers through rmnet0 (no check list = assume it works)
cell_ok() {
  [ -n "$CHECK_IPS" ] || return 0
  for H in $CHECK_IPS; do ping -c 1 -W 8 -I rmnet0 $H > /dev/null 2>&1 && return 0; done
  return 1
}
OKS=0
while true; do
  if wifi_ok; then
    if [ -n "$HOLD_PID" ]; then
      # failback: WiFi is usable again; require 2 good checks in a row (about 20 s apart)
      OKS=$((OKS+1))
      if [ $OKS -lt 2 ]; then sleep 20; continue; fi
      ip route replace default via $WGW dev wlan0 metric 10 2>/dev/null || ip route add default via $WGW dev wlan0 metric 10
      ip route del default dev rmnet0 2>/dev/null
      kill $HOLD_PID 2>/dev/null; sleep 2; kill -9 $HOLD_PID 2>/dev/null; HOLD_PID=""
      ip addr flush dev rmnet0 2>/dev/null; ip link set rmnet0 down 2>/dev/null
      write_dns "$WGW"
      # restart the tunnel (its supervisor relaunches it) so it reconnects over WiFi
      ps | grep "[s]sh -N -R $TUNNEL_BIND" | while read P REST; do kill $P 2>/dev/null; done
      log "wifi usable again (gw $WGW); default route back on wlan0, cellular call released"
    fi
    OKS=0; FAILS=0
    sleep 30; continue
  fi
  OKS=0
  if [ -n "$HOLD_PID" ] && kill -0 $HOLD_PID 2>/dev/null && \
     cell_ok; then
    FAILS=0
  else
    FAILS=$((FAILS+1))
  fi
  if [ -z "$HOLD_PID" ] || ! kill -0 $HOLD_PID 2>/dev/null || [ $FAILS -ge 3 ]; then
    FAILS=0
    INFO=$(qmistick /dev/smdcntl0 info 2>&1 | tr '\n' ' ')
    case "$INFO" in
      *SIM=ready*REG=registered*)
        [ -n "$HOLD_PID" ] && kill $HOLD_PID 2>/dev/null
        rm -f /tmp/call.env
        # raw-IP link layer on the kernel side (interface must be down); the matching WDA raw-IP
        # setting is made INSIDE "start" and held for the whole call (a separate "wda ip" run would
        # release its client and the modem would fall back to 802.3 and drop all uplink)
        ip addr flush dev rmnet0 2>/dev/null; ip link set rmnet0 down 2>/dev/null
        qmistick llp rmnet0 ip >> $LOG 2>&1
        QMI_HOLD=1 qmistick /dev/smdcntl0 start "$APN" "$APN_USER" "$APN_PASS" > /tmp/call.env 2>>$LOG &
        HOLD_PID=$!
        i=0; while ! grep -q QMI_DNS2 /tmp/call.env 2>/dev/null && [ $i -lt 70 ]; do sleep 1; i=$((i+1)); done
        if grep -q '^QMI_IP=[0-9]' /tmp/call.env; then
          . /tmp/call.env
          ip addr flush dev rmnet0 2>/dev/null
          if [ -n "$QMI_MASK" ]; then ifconfig rmnet0 $QMI_IP netmask $QMI_MASK up
          else ip addr add $QMI_IP/24 dev rmnet0; ip link set rmnet0 up; fi
          ip route replace default via ${QMI_GW} dev rmnet0 metric 900 onlink 2>/dev/null || \
            ip route replace default dev rmnet0 metric 900
          wifi_ok || write_dns "$QMI_DNS1" "$QMI_DNS2"
          log "data up: ip $QMI_IP gw $QMI_GW"
        else
          log "data call failed; $INFO"
        fi
        ;;
      *) log "waiting for SIM/network: $INFO" ;;
    esac
  fi
  sleep 30
done
