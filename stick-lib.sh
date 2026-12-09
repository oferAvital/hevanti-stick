#!/system/bin/sh
# Shared helpers for the stick's home page and WiFi settings (sourced by stick-start.sh and web-api.sh).
# Persistent settings live on /cache (normally mounted read-only; remounted rw only while writing):
#   /cache/stick-settings   EXTRA=1|0   (connect to other saved WiFi networks; missing file = ON)
#   /cache/stick-nets       "<ssid hex> <psk hex | ->" per line (the passphrase is stored hashed, never as typed)
ST_BASE=/alp/etc/wpa_base.conf
ST_CONF=/alp/etc/wpa_supplicant.conf

st_extra_on() { [ "$(sed -n 's/^EXTRA=//p' /cache/stick-settings 2>/dev/null | tail -1)" != 0 ]; }

# wpa_supplicant.conf = home network profiles (baked in, priority 10/9) + saved extras (priority 1) if the switch is on
st_wifi_conf() {
  { cat $ST_BASE
    if st_extra_on && [ -f /cache/stick-nets ]; then
      while read -r H P; do
        [ -n "$H" ] && [ -n "$P" ] || continue
        echo "network={"; echo "  ssid=$H"; echo "  scan_ssid=1"
        if [ "$P" = - ]; then echo "  key_mgmt=NONE"; else echo "  psk=$P"; fi
        echo "  priority=1"; echo "}"
      done < /cache/stick-nets
    fi
  } > $ST_CONF.new && mv $ST_CONF.new $ST_CONF
  chmod 600 $ST_CONF
}

st_wcli() { chroot /alp /sbin/wpa_cli -p /tmp/wpa "$@" 2>/dev/null; }
st_wifi_reload() { st_wcli reconfigure > /dev/null; }

# st_persist <source file> <name on /cache>: safe atomic write; /cache is read-only again afterwards
st_persist() {
  mount -o remount,rw /cache 2>/dev/null || return 1
  cp "$1" "/cache/.$2.tmp" && mv "/cache/.$2.tmp" "/cache/$2"; R=$?
  sync; mount -o remount,ro /cache 2>/dev/null
  return $R
}
