/*
 * a8wifi (12-01, batch 4 item 2): drive the kernel's simulated Wi-Fi station (xnu 0269, ADT wlan
 * "wlan,a8sim") through IO80211.framework's own Apple80211 API, the way wifid does, without the
 * user opening Settings: Open -> BindToInterface(en0) -> Scan -> Associate(A8-SIM) -> state /
 * SSID / RSSI -> (optionally) Disassociate. No radio is involved (the sim has none).
 * Plain C over dlsym (no SDK headers here), built like tools/a8mtl.
 *   a8wifi [scan | join | leave | all]      (default all = scan + join, stays joined)
 */
typedef void *CFTypeRef;
typedef const void *CFStringRef;
typedef const void *CFArrayRef;
typedef const void *CFDictionaryRef;
typedef long CFIndex;

extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *name);
extern int snprintf(char *buf, unsigned long size, const char *fmt, ...);
extern long write(int fd, const void *buf, unsigned long n);
extern int strcmp(const char *a, const char *b);
extern unsigned int sleep(unsigned int s);

#define P(...) do { char b_[1200]; int n_ = snprintf(b_, sizeof(b_), __VA_ARGS__); \
	if (n_ > 0) write(1, b_, (unsigned long)(n_ < (int)sizeof(b_) ? n_ : (int)sizeof(b_) - 1)); } while (0)

struct sockaddr { unsigned char sa_len, sa_family; char sa_data[14]; };
struct ifaddrs { struct ifaddrs *ifa_next; char *ifa_name; unsigned int ifa_flags; struct sockaddr *ifa_addr,
	*ifa_netmask, *ifa_dstaddr; void *ifa_data; };
extern int getifaddrs(struct ifaddrs **);

/* 12-01: every address of en0 (configd's: DHCP, then a 169.254 link-local one) */
static void
addrs(void)
{
	struct ifaddrs *a = 0, *i;
	if (getifaddrs(&a)) {
		P("a8wifi: getifaddrs failed\n");
		return;
	}
	for (i = a; i; i = i->ifa_next) {
		if (!i->ifa_name || strcmp(i->ifa_name, "en0") || !i->ifa_addr)
			continue;
		unsigned char *d = (unsigned char *)i->ifa_addr->sa_data;
		if (i->ifa_addr->sa_family == 2)
			P("a8wifi: en0 inet %u.%u.%u.%u flags 0x%x\n", d[2], d[3], d[4], d[5], i->ifa_flags);
		else
			P("a8wifi: en0 family %u flags 0x%x\n", i->ifa_addr->sa_family, i->ifa_flags);
	}
}


static CFStringRef (*cfstr)(void *, const char *, unsigned);
static CFStringRef (*cfdesc)(CFTypeRef);
static unsigned char (*cfgetc)(CFStringRef, char *, CFIndex, unsigned);
static CFIndex (*cfcount)(CFArrayRef);
static const void *(*cfat)(CFArrayRef, CFIndex);
static const void *(*cfget)(CFDictionaryRef, const void *);

static CFStringRef S(const char *c) { return cfstr(0, c, 0x08000100); }   /* kCFStringEncodingUTF8 */

static void
show(const char *what, CFTypeRef v)
{
	char buf[1100];
	buf[0] = 0;
	if (v)
		cfgetc(cfdesc(v), buf, sizeof(buf), 0x08000100);
	P("a8wifi: %s = %s\n", what, v ? buf : "(null)");
}

int
main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";
	if (!strcmp(mode, "addr")) {
		addrs();
		return 0;
	}
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
	void *io = dlopen("/System/Library/PrivateFrameworks/IO80211.framework/IO80211", 2);
	if (!cf || !io) {
		P("a8wifi: dlopen CoreFoundation %p IO80211 %p\n", cf, io);
		return 2;
	}
	*(void **)&cfstr = dlsym(cf, "CFStringCreateWithCString");
	*(void **)&cfdesc = dlsym(cf, "CFCopyDescription");
	*(void **)&cfgetc = dlsym(cf, "CFStringGetCString");
	*(void **)&cfcount = dlsym(cf, "CFArrayGetCount");
	*(void **)&cfat = dlsym(cf, "CFArrayGetValueAtIndex");
	*(void **)&cfget = dlsym(cf, "CFDictionaryGetValue");
	int (*open_)(void **) = dlsym(io, "Apple80211Open");
	int (*bind_)(void *, CFStringRef) = dlsym(io, "Apple80211BindToInterface");
	int (*scan_)(void *, CFArrayRef *, CFDictionaryRef) = dlsym(io, "Apple80211Scan");
	int (*assoc_)(void *, CFDictionaryRef, CFStringRef) = dlsym(io, "Apple80211Associate");
	int (*disassoc_)(void *) = dlsym(io, "Apple80211Disassociate");
	int (*copyval_)(void *, int, CFDictionaryRef, CFTypeRef *) = dlsym(io, "Apple80211CopyValue");
	int (*get_)(void *, int, int, void *, unsigned long) = dlsym(io, "Apple80211Get");
	int (*close_)(void *) = dlsym(io, "Apple80211Close");
	P("a8wifi: Open %p Bind %p Scan %p Associate %p Disassociate %p CopyValue %p Get %p\n",
	    open_, bind_, scan_, assoc_, disassoc_, copyval_, get_);
	if (!open_ || !bind_ || !scan_)
		return 3;
	void *h = 0;
	int rc = open_(&h);
	P("a8wifi: Apple80211Open -> %d (%p)\n", rc, h);
	if (rc || !h)
		return 4;
	rc = bind_(h, S("en0"));
	P("a8wifi: BindToInterface(en0) -> %d\n", rc);
	if (rc)
		return 5;
	if (get_) {
		unsigned char buf[16];
		int st = get_(h, 13, 0, buf, sizeof(buf));
		P("a8wifi: Get STATE -> %d (state %u)\n", st, buf[4]);
	}
	CFArrayRef res = 0;
	CFDictionaryRef pick = 0;
	if (!strcmp(mode, "scan") || !strcmp(mode, "all") || !strcmp(mode, "join")) {
		rc = scan_(h, &res, 0);
		P("a8wifi: Apple80211Scan -> %d, %ld result(s)\n", rc, res ? (long)cfcount(res) : -1L);
		for (CFIndex i = 0; res && i < cfcount(res); i++) {
			CFDictionaryRef d = cfat(res, i);
			show("  SSID_STR", cfget(d, S("SSID_STR")));
			show("  BSSID", cfget(d, S("BSSID")));
			show("  CHANNEL", cfget(d, S("CHANNEL")));
			show("  RSSI", cfget(d, S("RSSI")));
			if (!pick)
				pick = d;
		}
	}
	if ((!strcmp(mode, "join") || !strcmp(mode, "all")) && assoc_) {
		if (!pick) {
			P("a8wifi: nothing to join\n");
			return 6;
		}
		rc = assoc_(h, pick, 0);
		P("a8wifi: Apple80211Associate(A8-SIM, open) -> %d\n", rc);
		sleep(2);
	}
	if (!strcmp(mode, "leave") && disassoc_) {
		rc = disassoc_(h);
		P("a8wifi: Apple80211Disassociate -> %d\n", rc);
	}
	if (copyval_) {
		static const struct { int type; const char *name; } q[] = {
			{ 13, "STATE" }, { 1, "SSID" }, { 9, "BSSID" }, { 4, "CHANNEL" }, { 16, "RSSI" },
			{ 103, "CURRENT_NETWORK" },
		};
		for (unsigned i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
			CFTypeRef v = 0;
			int r = copyval_(h, q[i].type, 0, &v);
			char what[64];
			snprintf(what, sizeof(what), "CopyValue %s (%d) rc %d", q[i].name, q[i].type, r);
			show(what, v);
		}
	}
	if (close_)
		close_(h);
	addrs();
	P("a8wifi: done\n");
	return 0;
}
