# Gold Touch 4G LTE USB modem stick custom firmware: WiFi client + cellular failover + reverse SSH tunnel

Custom firmware for the **Gold Touch 4G LTE USB modem stick (Qualcomm MSM8916 UFI-type dongle)**, board model string `SP970-B`: it joins your WiFi as a client, fails over automatically to the cellular network (QMI, `rmnet0`) when WiFi drops, returns to WiFi on its own, keeps a **reverse SSH tunnel (SOCKS)** to your server, and forwards incoming SMS. It runs standalone from USB power, no PC needed.

Keywords: MSM8916 UFI dongle, 4G LTE USB stick, Qualcomm MSM8916 custom boot image, QMI data call, rmnet raw-ip, WDA Set Data Format, bam_dmux, reverse SSH tunnel, SOCKS over SSH, SMS forwarding, WiFi failover to LTE, Alpine Linux on a modem stick, rmtfs, wpa_supplicant.

## What it does

- **WiFi client.** Joins your home WiFi with `wpa_supplicant` (prima/WCNSS driver module) and prefers it whenever it has working internet.
- **Automatic cellular failover and failback.** When WiFi loses the gateway or the internet, the stick brings up a QMI data call on the modem and moves the default route to `rmnet0`. When WiFi works again (two good checks in a row) it moves the route back to WiFi, releases the cellular call and restarts the tunnel. No manual action.
- **Reverse SSH tunnel (SOCKS).** The stick keeps `ssh -N -R` open to your server, so the server (or anything that can reach the server) can use the stick's current connection, WiFi or cellular, as an internet exit through a SOCKS5 port on the server. The tunnel is restarted automatically when the link changes.
- **SMS forwarding.** Incoming SMS are read from the modem and POSTed as JSON to a URL you choose. A message is deleted from the modem only after the server answered with HTTP 2xx, so nothing is lost while the network is down. Messages matching a pattern can additionally be forwarded as an SMS through an XML SMS gateway. A local list is served on port 8080 of the stick.
- **Local WiFi settings page.** A small web page on port 80 shows live status (WiFi, SIM, signal, tunnel, which link is used) and lets you add or remove extra WiFi networks. Changes are accepted only from the USB side; from WiFi the page is read-only.
- **Standalone.** Powered only over USB (charger or wall adapter). The USB data side also exposes adb and an RNDIS network for maintenance.

## Hardware

- SoC: Qualcomm **MSM8916** (the common "UFI" 4G dongle platform), downstream 3.10 kernel, 32-bit ARM (armv7).
- Modem data path: **`bam_dmux`** with **`rmnet0`** network interfaces; QMI control channels are the SMD ports **`/dev/smdcntl0`** and **`/dev/smdcntl1`**.
- The firmware lives in the **`boot` partition** (kernel + ramdisk). This project keeps the original kernel and device tree from the recovery image and replaces the ramdisk with a small Alpine Linux userland plus the scripts in this repository.
- WiFi: WCNSS "prima" driver as a loadable module built for the original kernel; the modem needs `rmtfs` to serve its calibration partitions.

## The raw-IP fix (rmnet raw-ip, WDA Set Data Format, 802.3, RX 0 bytes)

If you are googling for a stick on which the **QMI data call connects and an IP address is assigned, but `rmnet0` shows TX packets and RX stays at 0 bytes**, this is the fix.

**Symptom.** `qmicli`-style or hand-made QMI code starts a WDS data call successfully. You get an IP address, gateway and DNS from the modem, you configure `rmnet0`, and pings go out (TX counter rises) but nothing ever comes back (RX 0 bytes, even DNS from the carrier does not answer). Trying other APNs, IPv4 vs IPv4v6, QoS header off, or binding the data port changes nothing.

**Cause.** With the kernel interface in `raw-ip` link-layer mode, the modem must be told the same thing with the QMI **WDA "Set Data Format"** request (link-layer protocol = raw IP). But the modem keeps that setting only while the QMI client that sent it is still allocated. If you run it from a separate short-lived command (for example one `wda ip` invocation, or a one-shot `qmicli --wda-set-data-format`), the client is released when that process exits, and the modem **reverts to 802.3 (Ethernet) framing**. The kernel then sends raw IP packets to a modem that expects Ethernet frames, and the data path stays broken.

**Fix.** Send WDA Set Data Format (raw IP) **from inside the long-running data-call process and keep that WDA client open for the entire call**. In this project that is `cmd_start()` in `qmistick.c`: it allocates a WDA client, sets raw IP, then starts the WDS call and never releases the WDA client until the process gets SIGTERM/SIGINT or exits. `stick-start.sh` first puts the kernel side in raw-IP mode (`qmistick llp rmnet0 ip` with the interface down) and then runs `QMI_HOLD=1 qmistick /dev/smdcntl0 start "$APN" ...` as a background process that holds both the WDA and WDS clients. Set `QMI_NOWDA=1` to skip the WDA step (802.3 mode) for comparison.

With `qmicli` the same idea applies: keep the process that holds the WDA client alive (for example `qmicli --client-no-release-cid` together with a persistent client ID) instead of letting it release the client.

## Build

You need a Linux environment with an ARM cross compiler (WSL on Windows works), Python 3, and the original recovery image and prebuilt WiFi module for your stick.

1. Compile the QMI helper (static armv7):

   ```sh
   arm-linux-gnueabihf-gcc -O2 -static -o qmistick qmistick.c
   ```

2. Download the Alpine armv7 packages that the ramdisk needs into `apk/`:

   ```sh
   python fetch_apk.py openssh-client-default wpa_supplicant iw
   ```

3. Prepare your config and secrets (all git-ignored, never publish them): `stick.conf` (copy of `stick.conf.example`), a `wpa_supplicant.conf` with your WiFi network, and an SSH key pair whose public half is authorised on your server. Put the server's host key in a `known_hosts` file.

4. Build the boot image. Everything personal comes from environment variables, there are no defaults, and the script stops with a clear message if one is missing:

   ```sh
   export STICK_KEY_FILE=/path/to/tunnel_identity
   export STICK_WPA_CONF=/path/to/wpa_supplicant.conf
   export STICK_CONF=/path/to/stick.conf
   export STICK_KNOWN_HOSTS=/path/to/known_hosts      # optional, default ~/.ssh/known_hosts
   export STICK_WORK_DIR=/path/to/workdir             # holds backup/recovery.bin, dl32/ (Alpine minirootfs), wifi/wlan.ko, rmtfs-port/rmtfs-msm
   python build_boot.py stick-boot.img
   ```

   The script prints whether the image fits the boot partition.

`mkrootfs.py` merges the Alpine minirootfs and the downloaded packages into one tarball if you want to inspect the rootfs on a PC.

## Flash

**At your own risk.** A wrong write to the wrong partition can brick the stick. Before touching anything:

1. Read the original `boot` partition back with adb and **save it somewhere safe**: `adb shell dd if=/dev/block/bootdevice/by-name/boot of=/data/local/tmp/boot-orig.img`, then `adb pull` it.
2. Compute and compare `md5sum` of the partition on the device and of the pulled copy. Only continue if they match. Keep this backup forever, it is your way back.
3. Push the new image (`adb push stick-boot.img /data/local/tmp/`), verify its md5 on the device, and write it to the boot partition with `dd` (`of=/dev/block/bootdevice/by-name/boot`), then `sync`.
4. Read the partition back and check the md5 of the written range before rebooting.

If a partition table of your stick uses a different name or path, find it first with `ls /dev/block/bootdevice/by-name`.

## Configuration

All site-specific values live in `stick.conf`. Start from [`stick.conf.example`](stick.conf.example):

| Variable | Meaning |
| --- | --- |
| `TUNNEL_HOST`, `TUNNEL_USER`, `TUNNEL_PORT` | Your SSH server for the reverse tunnel |
| `TUNNEL_BIND_ADDR`, `TUNNEL_BIND_PORT` | Where the SOCKS listener opens on the server |
| `APN`, `APN_USER`, `APN_PASS` | Cellular access point and optional login |
| `DNS1`, `DNS2` | Extra resolvers (optional) |
| `CHECK_IPS` | Addresses pinged to test that a link really has internet |
| `USB_PREFIX`, `STICK_HOSTNAME` | USB network (first three octets) and DHCP host name |
| `SMS_FORWARD_URL`, `SMS_FORWARD_KEY_FILE` | Where SMS are POSTed as JSON, optional key file |
| `SMS_GW_*` | Optional second path: forward matching messages as an SMS through an XML SMS gateway |

At boot the stick reads the first file found of `/cache/stick.conf`, `/etc/stick.conf`, or `stick.conf` next to the script (the build bakes your file in as `/sbin/stick.conf`). `build_boot.py` takes the SSH key, the WiFi config and the config path from `STICK_KEY_FILE`, `STICK_WPA_CONF` and `STICK_CONF`.

## Repository layout

- `qmistick.c`: tiny static QMI client (info, SIM, data call with the held WDA client, SMS list/mark/delete, DHCP server for the USB network, small web server).
- `stick-start.sh`: supervisor started by init: modem bring-up, WiFi, tunnel, SMS, failover and failback.
- `stick-lib.sh`, `web-api.sh`, `web/index.html`: WiFi settings page and its backend.
- `build_boot.py`, `mkrootfs.py`, `fetch_apk.py`: image build helpers.

## Disclaimer

Not affiliated with Gold Touch or Qualcomm. Unofficial. Use at your own risk; flashing custom firmware can permanently damage the device and may void any warranty. Respect your carrier's terms and local law when forwarding SMS or routing traffic through the stick.

## License

MIT, see [LICENSE](LICENSE).
