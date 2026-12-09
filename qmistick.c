#define _GNU_SOURCE
/*
 * qmistick - tiny QMI client for the Gold Touch 4G LTE USB modem stick (Qualcomm MSM8916 UFI-type dongle, board model SP970-B, downstream 3.10 kernel).
 * Talks QMUX (with the 0x01 I/F byte) over an SMD control port such as /dev/smdcntl0.
 *
 *   qmistick <dev> info                 IMEI, SIM state, registration, signal
 *   qmistick <dev> start <apn> [user pass]
 *                                       start an IPv4 data call; prints shell variables
 *                                       QMI_HANDLE, QMI_IP, QMI_GW, QMI_MASK, QMI_DNS1, QMI_DNS2.
 *                                       The WDS client is NOT released, so the call stays up.
 *   qmistick <dev> stop <handle>        stop a data call
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SVC_CTL 0x00
#define SVC_WDS 0x01
#define SVC_DMS 0x02
#define SVC_NAS 0x03

static int fd;
static uint8_t txn8 = 1;
static uint16_t txn16 = 1;

struct tlvbuf { uint8_t d[1024]; int n; };

static void tlv_add(struct tlvbuf *b, uint8_t t, const void *v, uint16_t l)
{
	b->d[b->n++] = t;
	b->d[b->n++] = l & 0xff;
	b->d[b->n++] = l >> 8;
	memcpy(b->d + b->n, v, l);
	b->n += l;
}

/* find TLV in a message body; returns pointer and sets *len */
static const uint8_t *tlv_find(const uint8_t *p, int n, uint8_t t, int *len)
{
	int i = 0;
	while (i + 3 <= n) {
		int l = p[i + 1] | (p[i + 2] << 8);
		if (i + 3 + l > n)
			break;
		if (p[i] == t) {
			*len = l;
			return p + i + 3;
		}
		i += 3 + l;
	}
	return NULL;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* send a request and wait for the matching response; returns body length, body in out */
static int qmi_req(uint8_t svc, uint8_t client, uint16_t msgid, struct tlvbuf *tl, uint8_t *out, int outsz, int timeout_ms)
{
	uint8_t pkt[1200];
	int sdu_hdr = (svc == SVC_CTL) ? 6 : 7;
	int n = 0, tl_n = tl ? tl->n : 0;
	uint16_t qlen = 5 + sdu_hdr + tl_n;
	uint16_t my_txn;

	pkt[n++] = 0x01;
	pkt[n++] = qlen & 0xff; pkt[n++] = qlen >> 8;
	pkt[n++] = 0x00; pkt[n++] = svc; pkt[n++] = client;
	pkt[n++] = 0x00; /* request */
	if (svc == SVC_CTL) {
		my_txn = txn8++;
		pkt[n++] = my_txn;
	} else {
		my_txn = txn16++;
		pkt[n++] = my_txn & 0xff; pkt[n++] = my_txn >> 8;
	}
	pkt[n++] = msgid & 0xff; pkt[n++] = msgid >> 8;
	pkt[n++] = tl_n & 0xff; pkt[n++] = tl_n >> 8;
	if (tl_n)
		memcpy(pkt + n, tl->d, tl_n);
	n += tl_n;
	if (write(fd, pkt, n) != n) {
		perror("write");
		return -1;
	}

	for (;;) {
		struct pollfd pf = { fd, POLLIN, 0 };
		uint8_t in[4096];
		int r = poll(&pf, 1, timeout_ms);
		if (r <= 0) {
			fprintf(stderr, "timeout waiting for svc %u msg 0x%04x\n", svc, msgid);
			return -1;
		}
		r = read(fd, in, sizeof(in));
		if (r < 6 || in[0] != 0x01)
			continue;
		if (in[4] != svc || (svc != SVC_CTL && in[5] != client))
			continue;
		{
			const uint8_t *s = in + 6;
			uint16_t rtx, rid, rlen;
			uint8_t flags = s[0];
			if (svc == SVC_CTL) {
				rtx = s[1]; rid = le16(s + 2); rlen = le16(s + 4); s += 6;
				if (!(flags & 0x01))
					continue;
			} else {
				rtx = le16(s + 1); rid = le16(s + 3); rlen = le16(s + 5); s += 7;
				if (!(flags & 0x02))
					continue; /* indication */
			}
			if (rtx != my_txn || rid != msgid)
				continue;
			if (rlen > outsz)
				rlen = outsz;
			memcpy(out, s, rlen);
			return rlen;
		}
	}
}

/* returns QMI error code (0 = success), or -1 on transport failure */
static int qmi_result(const uint8_t *b, int n)
{
	int l;
	const uint8_t *r = tlv_find(b, n, 0x02, &l);
	if (!r || l < 4)
		return -1;
	return le16(r) == 0 ? 0 : le16(r + 2);
}

static int alloc_client(uint8_t svc)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t b[256];
	int n, l;
	const uint8_t *v;

	tlv_add(&t, 0x01, &svc, 1);
	n = qmi_req(SVC_CTL, 0, 0x0022, &t, b, sizeof(b), 5000);
	if (n < 0 || qmi_result(b, n)) {
		fprintf(stderr, "client alloc for service %u failed\n", svc);
		return -1;
	}
	v = tlv_find(b, n, 0x01, &l);
	return (v && l >= 2) ? v[1] : -1;
}

static void release_client(uint8_t svc, uint8_t cid)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t v[2] = { svc, cid }, b[64];
	tlv_add(&t, 0x01, v, 2);
	qmi_req(SVC_CTL, 0, 0x0023, &t, b, sizeof(b), 3000);
}

static void ip4(char *o, uint32_t a)
{
	sprintf(o, "%u.%u.%u.%u", (a >> 24) & 255, (a >> 16) & 255, (a >> 8) & 255, a & 255);
}

static int cmd_info(void)
{
	uint8_t b[2048];
	int n, l, c;
	const uint8_t *v;

	c = alloc_client(SVC_DMS);
	if (c >= 0) {
		n = qmi_req(SVC_DMS, c, 0x0025, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x11, &l)))
			printf("IMEI=%.*s\n", l, v);
		n = qmi_req(SVC_DMS, c, 0x0044, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l))) {
			const char *s[] = { "ready", "failed", "absent" };
			printf("SIM=%s\n", v[0] < 3 ? s[v[0]] : "unknown");
		}
		release_client(SVC_DMS, c);
	}
	c = alloc_client(SVC_NAS);
	if (c >= 0) {
		n = qmi_req(SVC_NAS, c, 0x0024, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l)) && l >= 4) {
			const char *rs[] = { "not-registered", "registered", "searching", "denied", "unknown" };
			printf("REG=%s PS_ATTACHED=%d\n", v[0] < 5 ? rs[v[0]] : "unknown", v[2] == 1);
		}
		if (n > 0 && (v = tlv_find(b, n, 0x12, &l)) && l >= 4)
			printf("MCC=%u MNC=%u\n", le16(v), le16(v + 2));
		n = qmi_req(SVC_NAS, c, 0x0020, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l)) && l >= 2)
			printf("SIGNAL_DBM=%d RADIO=%u\n", (int8_t)v[0], v[1]);
		release_client(SVC_NAS, c);
	}
	return 0;
}

static int wda_cid = -1;

static void wda_quit(int sig)
{
	(void)sig;
	if (wda_cid >= 0)
		release_client(0x1A, wda_cid);
	_exit(0);
}

static int cmd_start(const char *apn, const char *user, const char *pass)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t b[2048], fam = 4;
	char s1[20], s2[20], s3[20], s4[20], s5[20];
	int n, l, c, err;
	const uint8_t *v;
	uint32_t handle, mask = 0x0100 | 0x0200 | 0x0010; /* ip, gateway+mask, dns */

	c = alloc_client(SVC_WDS);
	if (c < 0)
		return 1;
	/* Bind this WDS client to the A2/BAM-DMUX data port that carries rmnetN, otherwise the modem
	 * sends the downlink somewhere else (uplink still works). QMI_SIO_PORT_A2_MUX_RMNET0 = 0x0E07. */
	/* FIX: in raw-IP mode the modem must be told "raw IP" (WDA Set Data Format, llp=2) by a QMI
	 * client that stays allocated for the whole call. A separate `wda ip` run releases its client
	 * and the modem reverts to 802.3, so it drops all uplink (RX 0). Hold the WDA client here, in the
	 * same process as the data call; it is released on SIGTERM/SIGINT (stop) or when the process exits.
	 * QMI_NOWDA=1 skips it (802.3 mode). */
	if (!getenv("QMI_NOWDA")) {
		uint8_t wb[256], qos = 0; uint32_t llp = 2, zero = 0; struct tlvbuf wt = { .n = 0 };
		int wn;
		wda_cid = alloc_client(0x1A);
		if (wda_cid >= 0) {
			tlv_add(&wt, 0x10, &qos, 1); tlv_add(&wt, 0x11, &llp, 4); tlv_add(&wt, 0x12, &zero, 4); tlv_add(&wt, 0x13, &zero, 4);
			wn = qmi_req(0x1A, wda_cid, 0x0020, &wt, wb, sizeof(wb), 5000);
			fprintf(stderr, "WDA raw-IP set: %d client %d\n", wn > 0 ? qmi_result(wb, wn) : -1, wda_cid);
			signal(SIGTERM, wda_quit);
			signal(SIGINT, wda_quit);
		} else
			fprintf(stderr, "WDA client alloc failed, continuing without\n");
	}
	if (getenv("QMI_SIO_PORT")) {
		uint16_t port = strtoul(getenv("QMI_SIO_PORT"), NULL, 0);
		struct tlvbuf bt = { .n = 0 };
		tlv_add(&bt, 0x01, &port, 2);
		n = qmi_req(SVC_WDS, c, 0x0089, &bt, b, sizeof(b), 5000);
		fprintf(stderr, "bind data port 0x%04x: %d\n", port, n > 0 ? qmi_result(b, n) : -1);
	}
	if (getenv("QMI_IPFAM")) {
		struct tlvbuf ft = { .n = 0 };
		uint8_t f4 = 4;
		tlv_add(&ft, 0x01, &f4, 1);
		n = qmi_req(SVC_WDS, c, 0x004D, &ft, b, sizeof(b), 5000);
		fprintf(stderr, "ip family pref: %d\n", n > 0 ? qmi_result(b, n) : -1);
	}
	tlv_add(&t, 0x14, apn, strlen(apn));
	if (user && *user) {
		uint8_t auth = 3; /* PAP or CHAP */
		tlv_add(&t, 0x16, &auth, 1);
		tlv_add(&t, 0x17, user, strlen(user));
		tlv_add(&t, 0x18, pass ? pass : "", pass ? strlen(pass) : 0);
	}
	tlv_add(&t, 0x19, &fam, 1);
	n = qmi_req(SVC_WDS, c, 0x0020, &t, b, sizeof(b), 60000);
	if (n < 0)
		return 1;
	err = qmi_result(b, n);
	if (err) {
		v = tlv_find(b, n, 0x10, &l);
		fprintf(stderr, "start network failed: error %d, call end reason %d\n",
			err, v && l >= 2 ? le16(v) : -1);
		release_client(SVC_WDS, c);
		return 1;
	}
	v = tlv_find(b, n, 0x01, &l);
	handle = v ? le32(v) : 0;

	t.n = 0;
	tlv_add(&t, 0x10, &mask, 4);
	n = qmi_req(SVC_WDS, c, 0x002D, &t, b, sizeof(b), 10000);
	s1[0] = s2[0] = s3[0] = s4[0] = s5[0] = 0;
	if (n > 0) {
		if ((v = tlv_find(b, n, 0x1E, &l)) && l >= 4) ip4(s1, le32(v));
		if ((v = tlv_find(b, n, 0x20, &l)) && l >= 4) ip4(s2, le32(v));
		if ((v = tlv_find(b, n, 0x21, &l)) && l >= 4) ip4(s3, le32(v));
		if ((v = tlv_find(b, n, 0x15, &l)) && l >= 4) ip4(s4, le32(v));
		if ((v = tlv_find(b, n, 0x16, &l)) && l >= 4) ip4(s5, le32(v));
	}
	printf("QMI_HANDLE=%u\nQMI_WDS_CID=%d\nQMI_IP=%s\nQMI_GW=%s\nQMI_MASK=%s\nQMI_DNS1=%s\nQMI_DNS2=%s\n",
	       handle, c, s1, s2, s3, s4, s5);
	fflush(stdout);
	/* client intentionally kept: releasing it would drop the call. With QMI_HOLD=1 keep
	 * the control port open too, in case closing the SMD channel tears the call down. */
	if (getenv("QMI_STATS")) {
		int k;
		for (k = 0; k < 6; k++) {
			uint32_t m2 = 0xFF;
			struct tlvbuf st = { .n = 0 };
			int t2;
			sleep(5);
			tlv_add(&st, 0x01, &m2, 4);
			n = qmi_req(SVC_WDS, c, 0x0024, &st, b, sizeof(b), 5000);
			fprintf(stderr, "STATS");
			for (t2 = 0x10; t2 <= 0x15; t2++)
				if (n > 0 && (v = tlv_find(b, n, t2, &l)) && l >= 4)
					fprintf(stderr, " T%02X=%u", t2, le32(v));
			fprintf(stderr, "\n");
		}
	}
	if (getenv("QMI_HOLD")) {
		close(1);
		for (;;)
			pause();
	}
	return 0;
}

static int cmd_stop(uint32_t handle)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t b[256];
	int n, c = alloc_client(SVC_WDS);
	if (c < 0)
		return 1;
	tlv_add(&t, 0x01, &handle, 4);
	n = qmi_req(SVC_WDS, c, 0x0021, &t, b, sizeof(b), 10000);
	release_client(SVC_WDS, c);
	return (n > 0 && qmi_result(b, n) == 0) ? 0 : 1;
}

/* ---------------- SMS (QMI WMS) ---------------- */
#define SVC_WMS 0x05

struct sbuf { char d[8192]; int n; };
static void sput(struct sbuf *s, const char *t)
{
	int l = strlen(t);
	if (s->n + l < (int)sizeof(s->d) - 1) { memcpy(s->d + s->n, t, l); s->n += l; }
	s->d[s->n] = 0;
}
static void sput_cp(struct sbuf *s, uint32_t c)
{
	char u[8];
	if (c == '"' || c == '\\') { u[0] = '\\'; u[1] = c; u[2] = 0; }
	else if (c < 0x20) sprintf(u, "\\u%04x", c);
	else if (c < 0x80) { u[0] = c; u[1] = 0; }
	else if (c < 0x800) { u[0] = 0xC0 | c >> 6; u[1] = 0x80 | (c & 63); u[2] = 0; }
	else if (c < 0x10000) { u[0] = 0xE0 | c >> 12; u[1] = 0x80 | ((c >> 6) & 63); u[2] = 0x80 | (c & 63); u[3] = 0; }
	else { u[0] = 0xF0 | c >> 18; u[1] = 0x80 | ((c >> 12) & 63); u[2] = 0x80 | ((c >> 6) & 63); u[3] = 0x80 | (c & 63); u[4] = 0; }
	sput(s, u);
}

/* GSM 03.38 default alphabet and extension table */
static const uint16_t gsm7[128] = {
	'@',0xA3,'$',0xA5,0xE8,0xE9,0xF9,0xEC,0xF2,0xC7,'\n',0xD8,0xF8,'\r',0xC5,0xE5,
	0x394,'_',0x3A6,0x393,0x39B,0x3A9,0x3A0,0x3A8,0x3A3,0x398,0x39E,0x1B,0xC6,0xE6,0xDF,0xC9,
	' ','!','"','#',0xA4,'%','&','\'','(',')','*','+',',','-','.','/',
	'0','1','2','3','4','5','6','7','8','9',':',';','<','=','>','?',
	0xA1,'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O',
	'P','Q','R','S','T','U','V','W','X','Y','Z',0xC4,0xD6,0xD1,0xDC,0xA7,
	0xBF,'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o',
	'p','q','r','s','t','u','v','w','x','y','z',0xE4,0xF6,0xF1,0xFC,0xE0 };
static uint32_t gsm7ext(int c)
{
	switch (c) {
	case 0x0A: return 0x0C; case 0x14: return '^'; case 0x28: return '{'; case 0x29: return '}';
	case 0x2F: return '\\'; case 0x3C: return '['; case 0x3D: return '~'; case 0x3E: return ']';
	case 0x40: return '|'; case 0x65: return 0x20AC; default: return '?';
	}
}
/* unpack nseptets 7-bit chars starting skipbits into the packed data */
static void gsm7_decode(struct sbuf *s, const uint8_t *p, int plen, int nsept, int skipbits)
{
	int i, esc = 0;
	for (i = 0; i < nsept; i++) {
		int bit = skipbits + i * 7, byte = bit / 8, sh = bit % 8, c;
		if (byte >= plen) break;
		c = p[byte] >> sh;
		if (sh > 1 && byte + 1 < plen) c |= p[byte + 1] << (8 - sh);
		c &= 0x7f;
		if (esc) { sput_cp(s, gsm7ext(c)); esc = 0; }
		else if (c == 0x1B) esc = 1;
		else sput_cp(s, gsm7[c]);
	}
}
static void ucs2_decode(struct sbuf *s, const uint8_t *p, int len)
{
	int i;
	for (i = 0; i + 1 < len; i += 2) {
		uint32_t c = p[i] << 8 | p[i + 1];
		if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {
			uint32_t lo = p[i + 2] << 8 | p[i + 3];
			c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
			i += 2;
		}
		sput_cp(s, c);
	}
}
static int bcd(uint8_t b) { return (b & 15) * 10 + (b >> 4); }

/* decode an SMS-DELIVER PDU (with leading SMSC address) into a JSON object */
static void pdu_to_json(struct sbuf *o, const uint8_t *p, int n)
{
	int i = 0, fo, oalen, oatype, pid, dcs, udl, udhl = 0, alph, k;
	char t[96];
	struct sbuf from = { .n = 0 }, txt = { .n = 0 };
	int cref = -1, ctot = 0, cseq = 0;

	from.d[0] = txt.d[0] = 0;
	if (n < 1) return;
	i = 1 + p[0];                       /* skip SMSC */
	if (i >= n) return;
	fo = p[i++];
	if ((fo & 3) != 0) {                /* not SMS-DELIVER */
		sput(o, "\"type\":\"other\"");
		return;
	}
	oalen = p[i++]; oatype = p[i++];
	if ((oatype & 0x70) == 0x50) {      /* alphanumeric sender (e.g. "ShopAlert") */
		gsm7_decode(&from, p + i, (oalen + 1) / 2, oalen * 4 / 7, 0);
	} else {
		if ((oatype & 0x70) == 0x10) sput(&from, "+");
		for (k = 0; k < oalen; k++) {
			int d = (p[i + k / 2] >> ((k & 1) * 4)) & 15;
			char c[2] = { d < 10 ? '0' + d : '?', 0 };
			sput(&from, c);
		}
	}
	i += (oalen + 1) / 2;
	pid = p[i++]; (void)pid;
	dcs = p[i++];
	if (i + 7 > n) return;
	{
		int tz = (p[i + 6] & 0xF7), q = bcd(tz) , neg = p[i + 6] & 0x08;
		sprintf(t, "20%02d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", bcd(p[i]), bcd(p[i + 1]), bcd(p[i + 2]),
			bcd(p[i + 3]), bcd(p[i + 4]), bcd(p[i + 5]), neg ? '-' : '+', q / 4, (q % 4) * 15);
	}
	i += 7;
	udl = p[i++];
	if (fo & 0x40) {                    /* user data header */
		int j;
		udhl = p[i];
		for (j = i + 1; j < i + 1 + udhl && j + 1 < n; j += 2 + p[j + 1]) {
			if (p[j] == 0x00 && p[j + 1] == 3) { cref = p[j + 2]; ctot = p[j + 3]; cseq = p[j + 4]; }
			if (p[j] == 0x08 && p[j + 1] == 4) { cref = p[j + 2] << 8 | p[j + 3]; ctot = p[j + 4]; cseq = p[j + 5]; }
		}
	}
	alph = (dcs & 0xC0) == 0 ? (dcs >> 2) & 3 : ((dcs & 0xF0) == 0xF0 ? (dcs >> 2) & 1 : 0);
	if (alph == 0) {                    /* GSM 7-bit */
		int hdrbits = (fo & 0x40) ? (udhl + 1) * 8 : 0;
		int fill = hdrbits ? (7 - hdrbits % 7) % 7 : 0;
		gsm7_decode(&txt, p + i, n - i, udl - (hdrbits + fill) / 7, hdrbits + fill);
	} else {
		int off = (fo & 0x40) ? udhl + 1 : 0, len = udl - off;
		if (i + off + len > n) len = n - i - off;
		if (alph == 2) ucs2_decode(&txt, p + i + off, len);
		else for (k = 0; k < len; k++) sput_cp(&txt, p[i + off + k]);
	}
	sput(o, "\"type\":\"deliver\",\"from\":\""); sput(o, from.d);
	sput(o, "\",\"time\":\""); sput(o, t);
	sput(o, "\",\"text\":\""); sput(o, txt.d); sput(o, "\"");
	if (cref >= 0) {
		sprintf(t, ",\"part\":{\"ref\":%d,\"total\":%d,\"seq\":%d}", cref, ctot, cseq);
		sput(o, t);
	}
}

/* print one line per stored message: "<storage> <index> <tag> <json>" (tag 1 = not yet handled) */
static int cmd_smslist(void)
{
	int c = alloc_client(SVC_WMS), st;
	uint8_t b[4096], mode = 1;
	if (c < 0)
		return 1;
	for (st = 0; st <= 1; st++) {          /* 0 = SIM, 1 = modem memory */
		struct tlvbuf t = { .n = 0 };
		uint8_t s8 = st;
		int n, l, cnt, m;
		const uint8_t *v;
		tlv_add(&t, 0x01, &s8, 1);
		tlv_add(&t, 0x11, &mode, 1);
		n = qmi_req(SVC_WMS, c, 0x0031, &t, b, sizeof(b), 10000);
		if (n < 0 || qmi_result(b, n) || !(v = tlv_find(b, n, 0x01, &l)) || l < 4)
			continue;
		cnt = le32(v);
		for (m = 0; m < cnt && 4 + m * 5 + 5 <= l; m++) {
			uint32_t idx = le32(v + 4 + m * 5);
			uint8_t rb[4096], key[5];
			struct tlvbuf r = { .n = 0 };
			const uint8_t *d;
			int rn, dl, k;
			struct sbuf o = { .n = 0 };
			key[0] = st; memcpy(key + 1, &idx, 4);
			tlv_add(&r, 0x01, key, 5);
			tlv_add(&r, 0x10, &mode, 1);
			rn = qmi_req(SVC_WMS, c, 0x0022, &r, rb, sizeof(rb), 10000);
			if (rn < 0 || qmi_result(rb, rn) || !(d = tlv_find(rb, rn, 0x01, &dl)) || dl < 4)
				continue;
			{
				int plen = le16(d + 2);
				char h[4];
				o.d[0] = 0;
				sput(&o, "{");
				pdu_to_json(&o, d + 4, plen);
				sput(&o, ",\"pdu\":\"");
				for (k = 0; k < plen; k++) { sprintf(h, "%02X", d[4 + k]); sput(&o, h); }
				sput(&o, "\"}");
				printf("%d %u %d %s\n", st, idx, d[0], o.d);   /* storage index tag json */
			}
		}
	}
	release_client(SVC_WMS, c);
	return 0;
}

static int cmd_smsdel(int st, uint32_t idx)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t b[256], s8 = st, mode = 1;
	int n, c = alloc_client(SVC_WMS);
	if (c < 0)
		return 1;
	tlv_add(&t, 0x01, &s8, 1);
	tlv_add(&t, 0x10, &idx, 4);
	tlv_add(&t, 0x12, &mode, 1);
	n = qmi_req(SVC_WMS, c, 0x0024, &t, b, sizeof(b), 10000);
	release_client(SVC_WMS, c);
	return (n > 0 && qmi_result(b, n) == 0) ? 0 : 1;
}

/* WMS routes: where the modem puts incoming SMS. Without Android's RIL the default may be
 * "transfer only" (handed to a listening client, never stored), so messages vanish.
 * "smsroute set" makes every class store-and-notify: class 2 on the SIM, others in modem memory. */
static int cmd_smsroute(int set)
{
	uint8_t b[512];
	int n, l, i, c = alloc_client(SVC_WMS);
	const uint8_t *v;
	if (c < 0)
		return 1;
	if (set) {
		struct tlvbuf t = { .n = 0 };
		uint8_t r[2 + 6 * 4], cls;
		r[0] = 6; r[1] = 0;
		for (cls = 0; cls < 6; cls++) {
			r[2 + cls * 4] = 0;                    /* point-to-point */
			r[3 + cls * 4] = cls;                  /* class 0..3, 4 = none, 5 = CDMA */
			r[4 + cls * 4] = 0;                    /* storage: SIM. The modem memory (EFS) is served
			                                          from RAM by rmtfs -r and is lost at power-off */
			r[5 + cls * 4] = 1;                    /* store and notify */
		}
		tlv_add(&t, 0x01, r, sizeof(r));
		n = qmi_req(SVC_WMS, c, 0x0032, &t, b, sizeof(b), 10000);
		printf("SET_ROUTES=%s\n", (n > 0 && qmi_result(b, n) == 0) ? "ok" : "failed");
	}
	n = qmi_req(SVC_WMS, c, 0x0033, NULL, b, sizeof(b), 10000);
	if (n > 0 && qmi_result(b, n) == 0 && (v = tlv_find(b, n, 0x01, &l)) && l >= 2)
		for (i = 0; i < (v[0] | v[1] << 8) && 2 + i * 4 + 4 <= l; i++)
			printf("ROUTE type=%d class=%d storage=%d action=%d\n",
			       v[2 + i * 4], v[3 + i * 4], v[4 + i * 4], v[5 + i * 4]);
	release_client(SVC_WMS, c);
	return 0;
}

/* WMS Modify Tag: mark a stored message as read (tag 0) once it has been handled */
static int cmd_smsmark(int st, uint32_t idx)
{
	struct tlvbuf t = { .n = 0 };
	uint8_t b[256], key[6], mode = 1;
	int n, c = alloc_client(SVC_WMS);
	if (c < 0)
		return 1;
	key[0] = st; memcpy(key + 1, &idx, 4); key[5] = 0;
	tlv_add(&t, 0x01, key, 6);
	tlv_add(&t, 0x10, &mode, 1);
	n = qmi_req(SVC_WMS, c, 0x0023, &t, b, sizeof(b), 10000);
	release_client(SVC_WMS, c);
	return (n > 0 && qmi_result(b, n) == 0) ? 0 : 1;
}

/* read one JSON line on stdin, print its "text" value unescaped and XML-escaped */
static int cmd_xmltext(void)
{
	static char line[16384];
	char *p, hx[5];
	if (!fgets(line, sizeof(line), stdin) || !(p = strstr(line, "\"text\":\"")))
		return 1;
	for (p += 8; *p && *p != '"'; p++) {
		unsigned c = (unsigned char)*p;
		if (c == '\\') {
			p++;
			if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
				memcpy(hx, p + 1, 4); hx[4] = 0;
				c = strtoul(hx, NULL, 16); p += 4;
			} else
				c = (unsigned char)*p;
		}
		if (c == '&') fputs("&amp;", stdout);
		else if (c == '<') fputs("&lt;", stdout);
		else if (c == '>') fputs("&gt;", stdout);
		else if (c == '\n') putchar('\n');
		else if (c >= 0x20 || c == '\t') putchar(c);
	}
	return 0;
}

/* tiny read-only web server for the home network: GET /<file> from dir */
static int cmd_serve(int port, const char *dir)
{
	int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in a;
	signal(SIGPIPE, SIG_IGN);
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET; a.sin_port = htons(port);
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 8) < 0) { perror("serve"); return 1; }
	for (;;) {
		char req[1024], path[300], hdr[256], buf[4096], name[64];
		struct timeval tv = { 5, 0 };
		int cs = accept(ls, NULL, NULL), n, f, i;
		if (cs < 0) continue;
		setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		n = recv(cs, req, sizeof(req) - 1, 0);
		if (n > 0) {
			req[n] = 0;
			name[0] = 0;
			if (!strncmp(req, "GET /", 5)) {
				for (i = 0; i < 60 && req[5 + i] && req[5 + i] != ' ' && req[5 + i] != '?'; i++) {
					char ch = req[5 + i];
					if (!(isalnum((unsigned char)ch) || ch == '.' || ch == '_' || ch == '-')) { i = -1; break; }
					name[i] = ch;
				}
				if (i == 0) strcpy(name, "index.html");
				else if (i > 0) name[i] = 0;
				else name[0] = 0;
				if (name[0] == '.') name[0] = 0;
			}
			snprintf(path, sizeof(path), "%s/%s", dir, name);
			f = name[0] ? open(path, O_RDONLY) : -1;
			if (f < 0) {
				const char *nf = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
				send(cs, nf, strlen(nf), 0);
			} else {
				const char *ct = strstr(name, ".html") ? "text/html; charset=utf-8" :
				                 strstr(name, ".json") ? "application/json; charset=utf-8" : "text/plain; charset=utf-8";
				snprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
				         "Cache-Control: no-store\r\nConnection: close\r\n\r\n", ct);
				send(cs, hdr, strlen(hdr), 0);
				while ((n = read(f, buf, sizeof(buf))) > 0)
					if (send(cs, buf, n, 0) != n) break;
				close(f);
			}
		}
		close(cs);
	}
}

/* self-test of the PDU decoder with known messages */
static int cmd_smstest(void)
{
	static const char *v[] = {
		/* GSM7 "hello test" from alphanumeric sender "TEST" */
		"000407D0D4E2940A0000622190210000000AE8329BFD06D1CB733A",
		/* UCS2 hebrew (shalom), part 1/2 ref 0x42, from fictional number +15555550100 */
		"00440B915155550501F00008622190210000000E05000342020105E905DC05D505DD",
		NULL };
	int i;
	for (i = 0; v[i]; i++) {
		uint8_t p[256];
		int n = strlen(v[i]) / 2, k;
		struct sbuf o = { .n = 0 };
		for (k = 0; k < n; k++) sscanf(v[i] + 2 * k, "%2hhx", &p[k]);
		o.d[0] = 0;
		pdu_to_json(&o, p, n);
		printf("{%s}\n", o.d);
	}
	return 0;
}

#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
/* msm rmnet: switch the link-layer protocol of an rmnet interface (it must be down).
 * SIOCDEVPRIVATE+1 = ethernet, +2 = raw IP, +3 = get. */
static int cmd_llp(const char *ifn, const char *mode)
{
	struct ifreq r;
	int s = socket(AF_INET, SOCK_DGRAM, 0), cmd;
	memset(&r, 0, sizeof(r));
	strncpy(r.ifr_name, ifn, IFNAMSIZ - 1);
	/* ip / eth / qosoff / qoson / open, or a raw hex ioctl number; get-type ioctls print the value */
	cmd = !strcmp(mode, "ip") ? 0x89F2 : !strcmp(mode, "eth") ? 0x89F1 : !strcmp(mode, "qosoff") ? 0x89F5 :
	      !strcmp(mode, "qoson") ? 0x89F4 : !strcmp(mode, "open") ? 0x89F8 : (int)strtoul(mode, NULL, 16);
	{
		static long val;
		r.ifr_ifru.ifru_data = (void *)&val;
		if (ioctl(s, cmd, &r) < 0) { perror("ioctl"); return 1; }
		printf("IOCTL_%X=ok data=%ld raw=%ld\n", cmd, val, (long)r.ifr_ifru.ifru_data);
	}
	return 0;
}

#include <arpa/inet.h>
#include <sys/wait.h>

/* ---- tiny DHCP server for the USB network (RNDIS): hands out an address and a netmask ONLY.
 * No router and no DNS option on purpose, so the PC never routes its internet through the stick. */
static int cmd_dhcpd(const char *ifn, const char *sip)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0), one = 1, i;
	struct sockaddr_in a, to;
	uint8_t p[600], r[320];
	uint32_t srv = inet_addr(sip);
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, ifn, strlen(ifn) + 1) < 0) { perror("dhcpd bindtodevice"); return 1; }
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET; a.sin_port = htons(67);
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { perror("dhcpd bind"); return 1; }
	for (;;) {
		int n = recv(s, p, sizeof(p), 0), type = 0, len;
		uint32_t sid = 0;
		uint8_t o[4];
		if (n < 241 || p[0] != 1 || memcmp(p + 236, "\x63\x82\x53\x63", 4)) continue;
		for (i = 240; i + 1 < n && p[i] != 255;) {
			if (p[i] == 0) { i++; continue; }
			len = p[i + 1];
			if (i + 2 + len > n) break;
			if (p[i] == 53 && len == 1) type = p[i + 2];
			if (p[i] == 54 && len == 4) memcpy(&sid, p + i + 2, 4);
			i += 2 + len;
		}
		if ((type != 1 && type != 3) || (sid && sid != srv)) continue;
		memset(r, 0, sizeof(r));
		r[0] = 2; r[1] = 1; r[2] = 6;
		memcpy(r + 4, p + 4, 4); memcpy(r + 10, p + 10, 2);
		memcpy(o, &srv, 4); o[3] = 100 + (p[33] + p[32] * 7) % 100;
		memcpy(r + 16, o, 4); memcpy(r + 20, &srv, 4);
		memcpy(r + 28, p + 28, 16);
		memcpy(r + 236, "\x63\x82\x53\x63", 4);
		i = 240;
		r[i++] = 53; r[i++] = 1; r[i++] = (type == 1) ? 2 : 5;
		r[i++] = 54; r[i++] = 4; memcpy(r + i, &srv, 4); i += 4;
		r[i++] = 51; r[i++] = 4; r[i++] = 0; r[i++] = 1; r[i++] = 0x51; r[i++] = 0x80;   /* 1 day */
		r[i++] = 1; r[i++] = 4; r[i++] = 255; r[i++] = 255; r[i++] = 255; r[i++] = 0;
		r[i++] = 255;
		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET; to.sin_port = htons(68); to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
		sendto(s, r, 300, 0, (struct sockaddr *)&to, sizeof(to));
	}
}

/* ---- the stick's home page server (port 80).
 * GET /            -> <dir>/index.html (and other plain files in <dir>)
 * GET  /api/<name> -> <script> get <name>   (read-only, any network)
 * POST /api/<name> -> <script> post <name>  (only from the USB network (STICK_USB_NET, default 192.168.0), and only with
 *                     the header "X-Stick-Web: 1"; form fields arrive as environment variables F_<field>) */
static void url_decode(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (*s == '+') *o++ = ' ';
		else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
			char h[3] = { s[1], s[2], 0 };
			*o++ = (char)strtol(h, NULL, 16); s += 2;
		} else *o++ = *s;
	}
	*o = 0;
}

static void web_reply(int cs, const char *code, const char *ctype, const char *body)
{
	char h[256];
	snprintf(h, sizeof(h), "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
	         "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, ctype, (int)strlen(body));
	send(cs, h, strlen(h), 0);
	send(cs, body, strlen(body), 0);
}

static void web_conn(int cs, const char *dir, const char *script)
{
	char req[4608], *hend, *body, name[64], path[300], buf[4096];
	int n = 0, i, clen = 0, usb, f;
	struct sockaddr_in pa; socklen_t pl = sizeof(pa);
	struct timeval tv = { 5, 0 };
	setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	while (n < (int)sizeof(req) - 1) {
		int k = recv(cs, req + n, sizeof(req) - 1 - n, 0);
		if (k <= 0) break;
		n += k; req[n] = 0;
		if ((hend = strstr(req, "\r\n\r\n"))) {
			char *c = strcasestr(req, "\r\ncontent-length:");
			clen = (c && c < hend) ? atoi(c + 17) : 0;
			if (clen < 0 || clen > 2000) { web_reply(cs, "413 Too Large", "text/plain", "too large"); return; }
			if (n >= (int)(hend + 4 - req) + clen) break;
		}
	}
	req[n] = 0;
	if (!(hend = strstr(req, "\r\n\r\n"))) return;
	body = hend + 4;
	body[clen < n - (int)(body - req) ? clen : n - (int)(body - req)] = 0;
	usb = 0;
	if (getpeername(cs, (struct sockaddr *)&pa, &pl) == 0) {
		/* USB network = first three octets in env STICK_USB_NET (default 192.168.0) */
		const char *un = getenv("STICK_USB_NET");
		char nb[40];
		snprintf(nb, sizeof(nb), "%s.0", un && *un ? un : "192.168.0");
		usb = (ntohl(pa.sin_addr.s_addr) & 0xFFFFFF00u) == (ntohl(inet_addr(nb)) & 0xFFFFFF00u);
	}
	if (!strncmp(req, "GET /", 5) || !strncmp(req, "POST /", 6)) {
		int post = req[0] == 'P';
		char *u = req + (post ? 6 : 5);
		for (i = 0; i < 60 && u[i] && u[i] != ' ' && u[i] != '?'; i++) {
			char ch = u[i];
			if (!(isalnum((unsigned char)ch) || ch == '.' || ch == '_' || ch == '-' || ch == '/')) { i = -1; break; }
			name[i] = ch;
		}
		if (i < 0) { web_reply(cs, "400 Bad Request", "text/plain", "bad"); return; }
		name[i] = 0;
		if (strstr(name, "..")) { web_reply(cs, "400 Bad Request", "text/plain", "bad"); return; }
		if (!strncmp(name, "api/", 4) && strchr(name + 4, '/') == NULL && name[4]) {
			pid_t pid;
			const char *hd = "HTTP/1.0 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
			if (post && !usb) { web_reply(cs, "403 Forbidden", "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"usb-only\"}"); return; }
			if (post && !strstr(req, "\r\nX-Stick-Web: 1")) { web_reply(cs, "403 Forbidden", "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"header\"}"); return; }
			send(cs, hd, strlen(hd), 0);
			pid = fork();
			if (pid == 0) {
				char *tok = body, *amp;
				signal(SIGPIPE, SIG_DFL);
				alarm(40);
				dup2(cs, 1); close(cs);
				setenv("CLIENT_USB", usb ? "1" : "0", 1);
				while (post && tok && *tok) {
					char *eq, key[40];
					amp = strchr(tok, '&'); if (amp) *amp = 0;
					eq = strchr(tok, '=');
					if (eq && eq - tok > 0 && eq - tok < 20) {
						*eq = 0;
						for (i = 0; tok[i] && (isalnum((unsigned char)tok[i]) || tok[i] == '_'); i++);
						if (!tok[i]) {
							int ok = 1;
							url_decode(eq + 1);
							for (i = 0; eq[1 + i]; i++) if ((unsigned char)eq[1 + i] < 0x20 || eq[1 + i] == 0x7f) ok = 0;
							snprintf(key, sizeof(key), "F_%s", tok);
							if (ok) setenv(key, eq + 1, 1);
						}
					}
					tok = amp ? amp + 1 : NULL;
				}
				execl(script, script, post ? "post" : "get", name + 4, (char *)NULL);
				_exit(1);
			}
			if (pid > 0) { signal(SIGCHLD, SIG_DFL); waitpid(pid, NULL, 0); }
			return;
		}
		if (post) { web_reply(cs, "404 Not Found", "text/plain", "no"); return; }
		if (!name[0]) strcpy(name, "index.html");
		if (name[0] == '.' || strchr(name, '/')) { web_reply(cs, "404 Not Found", "text/plain", "no"); return; }
		snprintf(path, sizeof(path), "%s/%s", dir, name);
		f = open(path, O_RDONLY);
		if (f < 0) { web_reply(cs, "404 Not Found", "text/plain", "not found"); return; }
		{
			const char *ct = strstr(name, ".html") ? "text/html; charset=utf-8" :
			                 strstr(name, ".css") ? "text/css; charset=utf-8" :
			                 strstr(name, ".js") ? "text/javascript; charset=utf-8" :
			                 strstr(name, ".png") ? "image/png" : "text/plain; charset=utf-8";
			char hdr[200];
			snprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", ct);
			send(cs, hdr, strlen(hdr), 0);
		}
		while ((n = read(f, buf, sizeof(buf))) > 0)
			if (send(cs, buf, n, 0) != n) break;
		close(f);
	}
}

static int cmd_webd(int port, const char *dir, const char *script)
{
	int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in a;
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET; a.sin_port = htons(port);
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 16) < 0) { perror("webd"); return 1; }
	for (;;) {
		int cs = accept(ls, NULL, NULL);
		if (cs < 0) continue;
		if (fork() == 0) {
			close(ls);
			web_conn(cs, dir, script);
			close(cs);
			_exit(0);
		}
		close(cs);
	}
}

int main(int argc, char **argv)
{
	if (argc >= 5 && !strcmp(argv[2], "webd"))
		return cmd_webd(atoi(argv[3]), argv[4], argc > 5 ? argv[5] : "/sbin/web-api.sh");
	if (argc >= 5 && !strcmp(argv[2], "dhcpd"))
		return cmd_dhcpd(argv[3], argv[4]);
	if (argc >= 3 && !strcmp(argv[2], "smstest"))
		return cmd_smstest();
	if (argc >= 4 && !strcmp(argv[2], "serve"))
		return cmd_serve(atoi(argv[3]), argc > 4 ? argv[4] : "/tmp/www");
	if (argc >= 3 && !strcmp(argv[2], "xmltext"))
		return cmd_xmltext();
	if (argc >= 4 && !strcmp(argv[1], "llp"))
		return cmd_llp(argv[2], argv[3]);
	if (argc < 3) {
		fprintf(stderr, "usage: %s <dev> info | start <apn> [user pass] | stop <handle>\n", argv[0]);
		return 2;
	}
	fd = open(argv[1], O_RDWR);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	if (!strcmp(argv[2], "info"))
		return cmd_info();
	if (!strcmp(argv[2], "start") && argc >= 4)
		return cmd_start(argv[3], argc > 4 ? argv[4] : NULL, argc > 5 ? argv[5] : NULL);
	if (!strcmp(argv[2], "stop") && argc >= 4)
		return cmd_stop(strtoul(argv[3], NULL, 0));
	if (!strcmp(argv[2], "online") || !strcmp(argv[2], "mode")) {
		/* DMS operating mode: 0 online, 1 low power, ... Without Android's RIL the modem may stay in
		 * low-power mode, which keeps the SIM and radio off. "online" switches it on. */
		uint8_t b[256], m = 0;
		int n, l, c = alloc_client(SVC_DMS);
		const uint8_t *v;
		if (c < 0)
			return 1;
		if (!strcmp(argv[2], "online")) {
			struct tlvbuf t = { .n = 0 };
			tlv_add(&t, 0x01, &m, 1);
			n = qmi_req(SVC_DMS, c, 0x002E, &t, b, sizeof(b), 10000);
			printf("SET_ONLINE=%s\n", n > 0 && qmi_result(b, n) == 0 ? "ok" : "failed");
		}
		n = qmi_req(SVC_DMS, c, 0x002D, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l)))
			printf("OPERATING_MODE=%u\n", v[0]);
		release_client(SVC_DMS, c);
		return 0;
	}
	if (!strcmp(argv[2], "sim")) {
		/* UIM Get Card Status: card state 0 absent, 1 present, 2 error; app state 7 = ready;
		 * PIN1 state 1 enabled-not-verified, 2 verified, 3 disabled, 4 blocked */
		uint8_t b[1024];
		int n, l, c = alloc_client(0x0B), s, a, i = 0;
		const uint8_t *v;
		if (c < 0)
			return 1;
		n = qmi_req(0x0B, c, 0x002F, NULL, b, sizeof(b), 10000);
		printf("UIM_RESULT=%d\n", n > 0 ? qmi_result(b, n) : -1);
		if (n > 0 && (v = tlv_find(b, n, 0x10, &l)) && l >= 9) {
			int slots = v[8];
			i = 9;
			for (s = 0; s < slots && i + 6 <= l; s++) {
				int apps;
				printf("SLOT%d CARD_STATE=%u UPIN=%u ERROR=%u\n", s, v[i], v[i + 1], v[i + 4]);
				apps = v[i + 5]; i += 6;
				for (a = 0; a < apps && i + 7 <= l; a++) {
					int aidl = v[i + 6];
					printf("  APP%d TYPE=%u STATE=%u PERSO=%u", a, v[i], v[i + 1], v[i + 2]);
					/* USIM/SIM app only "detected": nobody opened the provisioning session (Android's
					 * RIL normally does). Activate it so the modem reads the SIM and registers. */
					if (argc > 3 && !strcmp(argv[3], "activate") && (v[i] == 1 || v[i] == 2) && v[i + 1] == 1) {
						struct tlvbuf t = { .n = 0 };
						uint8_t sess[2] = { 0, 1 }, app[40], rb[256];
						int rn;
						app[0] = s + 1; app[1] = aidl;
						memcpy(app + 2, v + i + 7, aidl);
						tlv_add(&t, 0x01, sess, 2);
						tlv_add(&t, 0x10, app, 2 + aidl);
						rn = qmi_req(0x0B, c, 0x0038, &t, rb, sizeof(rb), 10000);
						printf(" ACTIVATE=%d", rn > 0 ? qmi_result(rb, rn) : -1);
					}
					i += 7 + aidl;
					if (i + 7 <= l) printf(" PIN1_STATE=%u PIN1_RETRIES=%u", v[i + 1], v[i + 2]);
					printf("\n");
					i += 7; /* univ_pin, pin1 state/retries/puk, pin2 state/retries/puk */
				}
			}
		}
		release_client(0x0B, c);
		return 0;
	}
	if (!strcmp(argv[2], "raw") && argc >= 5) {
		/* raw <svc> <msgid> [hex tlv bytes]: send one request on a fresh client, print the response hex */
		uint8_t b[2048], svc = strtoul(argv[3], NULL, 0);
		struct tlvbuf t = { .n = 0 };
		int n, c, i, k;
		c = alloc_client(svc);
		if (c < 0)
			return 1;
		if (argc >= 6)
			for (i = 0, k = strlen(argv[5]) / 2; i < k && t.n < 1000; i++) {
				char h[3] = { argv[5][2 * i], argv[5][2 * i + 1], 0 };
				t.d[t.n++] = strtoul(h, NULL, 16);
			}
		n = qmi_req(svc, c, strtoul(argv[4], NULL, 0), argc >= 6 ? &t : NULL, b, sizeof(b), 8000);
		printf("RAW_LEN=%d\n", n);
		for (i = 0; i < n; i++)
			printf("%02x", b[i]);
		printf("\n");
		release_client(svc, c);
		return 0;
	}
	if (!strcmp(argv[2], "services")) {
		uint8_t b[1024];
		int n, l, k;
		const uint8_t *v;
		n = qmi_req(SVC_CTL, 0, 0x0021, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l)) && l >= 1)
			for (k = 0; k < v[0] && 1 + k * 5 + 5 <= l; k++)
				printf("SVC 0x%02X v%u.%u\n", v[1 + k * 5], le16(v + 2 + k * 5), le16(v + 4 + k * 5));
		return 0;
	}
	if (!strcmp(argv[2], "stats")) {
		/* WDS packet statistics as the modem sees them on this port */
		uint8_t b[512];
		uint32_t mask = 0xFF;
		int n, l, c = alloc_client(SVC_WDS), t2;
		const uint8_t *v;
		struct tlvbuf t = { .n = 0 };
		if (c < 0)
			return 1;
		tlv_add(&t, 0x01, &mask, 4);
		n = qmi_req(SVC_WDS, c, 0x0024, &t, b, sizeof(b), 5000);
		printf("STATS_RESULT=%d", n > 0 ? qmi_result(b, n) : -1);
		for (t2 = 0x10; t2 <= 0x15; t2++)
			if (n > 0 && (v = tlv_find(b, n, t2, &l)) && l >= 4)
				printf(" T%02X=%u", t2, le32(v));
		printf("\n");
		n = qmi_req(SVC_WDS, c, 0x0022, NULL, b, sizeof(b), 5000);   /* packet service status */
		if (n > 0 && (v = tlv_find(b, n, 0x01, &l)))
			printf("CONN_STATUS=%u\n", v[0]);
		release_client(SVC_WDS, c);
		return 0;
	}
	if (!strcmp(argv[2], "wda")) {
		/* WDA Set/Get Data Format: link layer protocol 1 = 802.3 ethernet, 2 = raw IP */
		uint8_t b[256], qos = 0;
		uint32_t llp = (argc > 3 && !strcmp(argv[3], "ip")) ? 2 : 1, zero = 0;
		int n, l, c = alloc_client(0x1A);
		const uint8_t *v;
		struct tlvbuf t = { .n = 0 };
		if (c < 0)
			return 1;
		if (argc > 3) {
			tlv_add(&t, 0x10, &qos, 1);
			tlv_add(&t, 0x11, &llp, 4);
			tlv_add(&t, 0x12, &zero, 4);
			tlv_add(&t, 0x13, &zero, 4);
			n = qmi_req(0x1A, c, 0x0020, &t, b, sizeof(b), 5000);
			printf("WDA_SET=%d\n", n > 0 ? qmi_result(b, n) : -1);
		}
		n = qmi_req(0x1A, c, 0x0021, NULL, b, sizeof(b), 5000);
		if (n > 0 && (v = tlv_find(b, n, 0x11, &l)) && l >= 4)
			printf("WDA_LLP=%u\n", le32(v));
		release_client(0x1A, c);
		return 0;
	}
	if (!strcmp(argv[2], "smslist"))
		return cmd_smslist();
	if (!strcmp(argv[2], "smsdel") && argc >= 5)
		return cmd_smsdel(atoi(argv[3]), strtoul(argv[4], NULL, 0));
	if (!strcmp(argv[2], "smsroute"))
		return cmd_smsroute(argc >= 4 && !strcmp(argv[3], "set"));
	if (!strcmp(argv[2], "smsmark") && argc >= 5)
		return cmd_smsmark(atoi(argv[3]), strtoul(argv[4], NULL, 0));
	fprintf(stderr, "bad command\n");
	return 2;
}
