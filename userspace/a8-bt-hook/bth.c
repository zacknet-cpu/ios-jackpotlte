/*
 * a8-bt-hook (12-01, standing approval 12-01d: bluetoothd only, BT try boots,
 * listen-only limits unchanged).  Loaded into bluetoothd by the kernel's
 * jtexecinject.
 *
 * bluetoothd 16.5 makes its controller singleton in a dispatch_once
 * (0x10029abe8): BT_CHIP "ACI BT" gives type 2000 (Apple's PCIe/Skywalk
 * transport, which this phone does not have), otherwise a chain of
 * MGIsDeviceOneOfType(model, ..., NULL) checks picks a Broadcom type.  This
 * phone is none of those models, so no controller is made.  The hook answers
 * YES for exactly one of those calls, the one at 0x10029b098 (returns to
 * 0x10029b09c), which makes type 12 = BCM_4355C0 (iPhone 8/X), a UART chip:
 * bluetoothd then uses BT_HCI_TRANSPORT=H4:POSIX:com.apple.uart.bluetooth
 * (set by the kernel), our H4 kernel control.  Every other call goes to the
 * real function unchanged.  Run the kernel with a8btchip=0 so BT_CHIP is not
 * set.  Nothing else is touched.
 *
 * How: a constructor (runs before bluetoothd's main) swaps bluetoothd's own GOT
 * slot for MGIsDeviceOneOfType (0x1007f49e0 + slide), only if it holds the real
 * function's address.  dyld's __interpose was not used: on this port it was
 * not applied once the environment held more than two variables (a8airrun
 * tests 12-01), and the kernel gives bluetoothd five.
 */
typedef unsigned long uintptr_t;
typedef unsigned long size_t;
typedef struct __sFILE FILE;
extern FILE *__stderrp;
#define stderr __stderrp
#define NULL ((void *)0)
extern int fprintf(FILE *, const char *, ...);
extern const char *getprogname(void);
extern int strcmp(const char *, const char *);
extern unsigned int _dyld_image_count(void);
extern const char *_dyld_get_image_name(unsigned int);
extern const void *_dyld_get_image_header(unsigned int);
extern long _dyld_get_image_vmaddr_slide(unsigned int);
extern int mprotect(void *, size_t, int);
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
extern int dladdr(const void *, Dl_info *);
extern FILE *__stdoutp;
extern int fflush(FILE *);
extern size_t strlen(const char *);
extern int MGIsDeviceOneOfType(const void *, ...);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);

#define BTH_TYPE12_OFF  0x29b09cUL      /* bluetoothd 16.5: 0x10029b09c, after bl MGIsDeviceOneOfType -> type 12 */
#define BTH_PROGRAM     "/usr/sbin/bluetoothd"
#define BTH_GOT_MG      0x1007f49e0UL   /* bluetoothd 16.5 __DATA_CONST __got: _MGIsDeviceOneOfType */
#define BTH_GOT_EXIT_   0x1007f53f8UL   /* __got: _exit */
#define BTH_GOT_EXIT    0x1007f5810UL   /* __got: exit */
#define BTH_GOT_SOCKET  0x1007f62c0UL   /* __got: socket */
#define BTH_GOT_CONNECT 0x1007f5678UL   /* __got: connect */
#define BTH_GOT_IOCTL   0x1007f58b8UL   /* __got: ioctl */
#define BTH_MH_EXECUTE  2
#define BTH_PAGE        0x4000UL

static int (*bth_real)(const void *, ...) = MGIsDeviceOneOfType;
extern void exit(int);
extern void _exit(int);
static uintptr_t bth_base;
#define BTH_MAX_ARGS    32

static int bth_hits, bth_passed;

/* stderr (bluetoothd's, on the console with "tee bluetoothd") and stdout (a8airrun tests). */
static void
bth_log(const char *what, int value)
{
	fprintf(stderr, "A8 BTH: %s: %s (%d)\n", getprogname(), what, value);
	fprintf(__stdoutp, "A8 BTH: %s: %s (%d)\n", getprogname(), what, value);
	fflush(__stdoutp);
}

static int
bth_MGIsDeviceOneOfType(const void *first, ...)
{
	uintptr_t ra = (uintptr_t)__builtin_return_address(0);
	Dl_info di = { 0 };
	size_t fl;
	const void *v[BTH_MAX_ARGS] = { 0 };
	__builtin_va_list ap;
	int i, r;

	/* The caller's own image (an inserted library is image 0, not the program). */
	if (dladdr((const void *)ra, &di) != 0 && di.dli_fname != NULL && di.dli_fbase != NULL &&
	    (fl = strlen(di.dli_fname)) >= sizeof(BTH_PROGRAM) - 1 &&
	    strcmp(di.dli_fname + fl - (sizeof(BTH_PROGRAM) - 1), BTH_PROGRAM) == 0 &&
	    ra - (uintptr_t)di.dli_fbase == BTH_TYPE12_OFF) {
		if (bth_hits++ < 4) {
			bth_log("controller check -> YES (type 12 BCM_4355C0, H4)", 0);
		}
		return 1;
	}
	/* Pass-through: the list is pointers ending in NULL (bluetoothd passes up
	 * to 11); the real function stops at the NULL, so extra zero args are unread. */
	__builtin_va_start(ap, first);
	for (i = 0; i < BTH_MAX_ARGS - 1; i++) {
		v[i] = __builtin_va_arg(ap, const void *);
		if (v[i] == NULL) {
			break;
		}
	}
	__builtin_va_end(ap);
	r = bth_real(first, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
	    v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18],
	    v[19], v[20], v[21], v[22], v[23], v[24], v[25], v[26], v[27], v[28], v[29],
	    v[30], NULL);
	if (bth_passed++ < 2) {
		bth_log("MGIsDeviceOneOfType passed through", r);
	}
	return r;
}

/* Diagnosis only: which of bluetoothd's exit()/_exit() calls ends it (offset in
 * bluetoothd, e.g. 0x907e4 = "Bluetooth error - restarting"), then exit as asked. */
static void
bth_exit_common(const char *which, int code, uintptr_t ra)
{
	char m[96];
	static const char hex[] = "0123456789abcdef";
	uintptr_t off = ra - bth_base;
	int i, k = 0;
	const char *w;

	for (w = which; *w != 0 && k < 40; w++) {
		m[k++] = *w;
	}
	m[k++] = ' '; m[k++] = '+'; m[k++] = '0'; m[k++] = 'x';
	for (i = 28; i >= 0; i -= 4) {
		m[k++] = hex[(off >> i) & 0xf];
	}
	m[k] = 0;
	bth_log(m, code);
}

static void
bth_exit(int code)
{
	bth_exit_common("bluetoothd calls exit() from", code, (uintptr_t)__builtin_return_address(0));
	exit(code);
}

static void
bth_exit_(int code)
{
	uintptr_t ra = (uintptr_t)__builtin_return_address(0);
	uintptr_t *fp = __builtin_frame_address(0);

	bth_exit_common("bluetoothd calls _exit() from", code, ra);
	/* 0x90778: in bluetoothd's restart routine (0x100090734, args reason, context:
	 * saved x20/x19 just below its frame pointer); log them and its caller. */
	if (ra - bth_base == 0x90778UL && fp != NULL && fp[0] != 0) {
		uintptr_t *ffp = (uintptr_t *)fp[0];
		const char *ctx = (const char *)ffp[-1];

		bth_exit_common("restart routine called from", (int)ffp[-2], ffp[1]);
		if (ctx != NULL) {
			fprintf(stderr, "A8 BTH: restart context: %.200s\n", ctx);
		}
		if (ffp[0] != 0) {
			bth_exit_common("  whose caller is", 0, ((uintptr_t *)ffp[0])[1]);
		}
	}
	_exit(code);
}

/* Diagnosis only: the transport's kernel-control calls and their results. */
extern int socket(int, int, int);
extern int connect(int, const void *, unsigned int);
extern int ioctl(int, unsigned long, ...);
extern int *__error(void);
static int bth_netlog;

static int
bth_socket(int d, int t, int p)
{
	int r = socket(d, t, p), e = *__error();

	if (d == 32 && bth_netlog++ < 12) {     /* PF_SYSTEM */
		fprintf(stderr, "A8 BTH: socket(PF_SYSTEM, %d, %d) = %d errno %d\n", t, p, r, r < 0 ? e : 0);
	}
	*__error() = e;
	return r;
}

static int
bth_ioctl(int fd, unsigned long req, ...)
{
	/* 12-02 night: ioctl is variadic; on Apple arm64 the third argument is on the stack, so a
	 * non-variadic wrapper read a wrong pointer (4 bytes into bluetoothd's ctl_info: the kernel
	 * saw "apple.uart.bluetooth" and wrote the id where bluetoothd did not look -> connect with
	 * id 0, ENOENT, try 48). */
	__builtin_va_list ap;
	void *arg;
	__builtin_va_start(ap, req);
	arg = __builtin_va_arg(ap, void *);
	__builtin_va_end(ap);
	int r = ioctl(fd, req, arg), e = *__error();

	if (req == 0xc0644e03UL && bth_netlog++ < 12) {   /* CTLIOCGINFO { id, name[96] } */
		fprintf(stderr, "A8 BTH: CTLIOCGINFO(%.96s) = %d errno %d id %u\n", (const char *)arg + 4, r, r < 0 ? e : 0,
		    *(const unsigned int *)arg);
	}
	*__error() = e;
	return r;
}

static int
bth_connect(int fd, const void *sa, unsigned int len)
{
	int r = connect(fd, sa, len), e = *__error();
	const unsigned char *b = sa;

	if (b != NULL && len >= 2 && b[1] == 32 && bth_netlog++ < 12) {   /* AF_SYSTEM */
		fprintf(stderr, "A8 BTH: connect(AF_SYSTEM, len %u, sysaddr %u id %u unit %u) = %d errno %d\n", len,
		    (unsigned)(b[2] | b[3] << 8), *(const unsigned int *)(b + 4), *(const unsigned int *)(b + 8), r, r < 0 ? e : 0);
	}
	*__error() = e;
	return r;
}

static void
bth_swap(uintptr_t at, const void *expect, const void *with, const char *name)
{
	const void **slot = (const void **)at;
	uintptr_t page = at & ~(BTH_PAGE - 1);

	if (*slot != expect) {
		bth_log(name, -1);
		return;
	}
	if (mprotect((void *)page, BTH_PAGE, 3) != 0) {
		bth_log(name, -2);
		return;
	}
	*slot = with;
	(void)mprotect((void *)page, BTH_PAGE, 1);
}

static int
bth_ends_with(const char *s, const char *tail)
{
	size_t a, b;

	if (s == NULL) {
		return 0;
	}
	a = strlen(s);
	b = strlen(tail);
	return a >= b && strcmp(s + a - b, tail) == 0;
}

/*
 * 12-02 night (diagnosis, same approval 12-01d): bluetoothd still ends with restart reason 130
 * from a C++ catch at +0x5993b0 in its startup function.  bluetoothd imports no __cxa_throw, so
 * the exception is most likely an Objective-C one raised inside a framework.  libobjc calls the
 * exception preprocessor for every objc_exception_throw: log class, name, reason and the call
 * stack (image + offset, nearest symbol), then hand the exception on unchanged.
 */
typedef void *bth_id;
static bth_id (*bth_prev_pre)(bth_id);
static void *bth_msgsend, *(*bth_selreg)(const char *);
static const char *(*bth_clsname)(bth_id);

static const char *
bth_ostr(bth_id o, const char *sel)
{
	bth_id s;
	const char *c;
	if (o == NULL || bth_msgsend == NULL) {
		return "(nil)";
	}
	s = ((bth_id (*)(bth_id, void *))bth_msgsend)(o, bth_selreg(sel));
	if (s == NULL) {
		return "(nil)";
	}
	c = ((const char *(*)(bth_id, void *))bth_msgsend)(s, bth_selreg("UTF8String"));
	return c ? c : "(nil)";
}

static const char *
bth_base_name(const char *p)
{
	const char *b = p;
	for (; p && *p; p++) {
		if (*p == '/') {
			b = p + 1;
		}
	}
	return b ? b : "?";
}

static bth_id
bth_exc_pre(bth_id exc)
{
	static int n;
	uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
	int k;

	if (n++ < 6) {
		fprintf(stderr, "A8 BTH: ObjC exception %d: class %s name %s\n", n, bth_clsname ? bth_clsname(exc) : "?",
		    bth_ostr(exc, "name"));
		fprintf(stderr, "A8 BTH:   reason %.200s\n", bth_ostr(exc, "reason"));
		for (k = 0; k < 16 && fp != NULL; k++) {
			uintptr_t ra = fp[1], *nx = (uintptr_t *)fp[0];
			Dl_info di = { 0 };
			if (dladdr((const void *)ra, &di) != 0 && di.dli_fname != NULL) {
				fprintf(stderr, "A8 BTH:   #%d %s+0x%lx (%s+0x%lx)\n", k, bth_base_name(di.dli_fname),
				    (unsigned long)(ra - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?",
				    (unsigned long)(di.dli_saddr ? ra - (uintptr_t)di.dli_saddr : 0));
			}
			if (nx <= fp) {
				break;
			}
			fp = nx;
		}
		fflush(stderr);
	}
	return bth_prev_pre ? bth_prev_pre(exc) : exc;
}

static void
bth_watch_objc_exceptions(void)
{
	void *o = dlopen("/usr/lib/libobjc.A.dylib", 1);
	bth_id (*set)(bth_id (*)(bth_id));
	if (o == NULL) {
		bth_log("libobjc not found: no exception log", 0);
		return;
	}
	bth_msgsend = dlsym(o, "objc_msgSend");
	bth_selreg = (void *(*)(const char *))dlsym(o, "sel_registerName");
	bth_clsname = (const char *(*)(bth_id))dlsym(o, "object_getClassName");
	set = (bth_id (*)(bth_id (*)(bth_id)))dlsym(o, "objc_setExceptionPreprocessor");
	if (set == NULL || bth_selreg == NULL || bth_msgsend == NULL) {
		bth_log("objc_setExceptionPreprocessor not found: no exception log", 0);
		return;
	}
	bth_prev_pre = set(bth_exc_pre);
	bth_log("ObjC exception preprocessor set", 1);
}

/*
 * 12-02 night (diagnosis, approval 12-01d): the restart-130 path is "LeSecurityManager hit a
 * keychain problem." (bluetoothd +0x595a30, string 0x10073ccbf).  Log every keychain call
 * bluetoothd makes: status, caller offset, and only the item's class / service / account /
 * access group / accessibility (never key data).  And MKBDeviceUnlockedSinceBoot's answer.
 */
#define BTH_GOT_SECADD    0x1007f4c28UL
#define BTH_GOT_SECCOPY   0x1007f4c30UL
#define BTH_GOT_SECDEL    0x1007f4c38UL
#define BTH_GOT_SECUPD    0x1007f4c40UL
#define BTH_GOT_MKBUNLOCK 0x1007f49e8UL
static int (*bth_r_add)(const void *, const void **), (*bth_r_copy)(const void *, const void **);
static int (*bth_r_del)(const void *), (*bth_r_upd)(const void *, const void *), (*bth_r_mkb)(void);
static const void *(*bth_cfget)(const void *, const void *);
static const void *(*bth_cfstr)(const void *, const char *, unsigned);
static int (*bth_cfcstr)(const void *, char *, long, unsigned);
static unsigned long (*bth_cftypeid)(const void *), bth_strtype;

static void
bth_key(const void *dict, const char *k, char *out, int max)
{
	const void *v = NULL;
	out[0] = 0;
	if (dict && bth_cfget && bth_cfstr) {
		v = bth_cfget(dict, bth_cfstr(NULL, k, 0x08000100));
	}
	if (v && bth_cftypeid && bth_cftypeid(v) == bth_strtype && bth_cfcstr) {
		bth_cfcstr(v, out, max, 0x08000100);
	} else if (v) {
		out[0] = '*'; out[1] = 0;
	}
}

static void
bth_sec_log(const char *fn, int st, const void *q, uintptr_t ra)
{
	static int n;
	char c[24], sv[64], ac[64], ag[64], pd[16];
	if (n++ >= 40) {
		return;
	}
	bth_key(q, "class", c, sizeof(c));
	bth_key(q, "svce", sv, sizeof(sv));
	bth_key(q, "acct", ac, sizeof(ac));
	bth_key(q, "agrp", ag, sizeof(ag));
	bth_key(q, "pdmn", pd, sizeof(pd));
	fprintf(stderr, "A8 BTH: %s -> %d from +0x%lx: class %s svce %s acct %s agrp %s pdmn %s\n", fn, st,
	    (unsigned long)(ra - bth_base), c, sv, ac, ag, pd);
	fflush(stderr);
}

static int
bth_SecItemAdd(const void *a, const void **r)
{
	int st = bth_r_add(a, r);
	bth_sec_log("SecItemAdd", st, a, (uintptr_t)__builtin_return_address(0));
	return st;
}

static int
bth_SecItemCopyMatching(const void *q, const void **r)
{
	int st = bth_r_copy(q, r);
	bth_sec_log("SecItemCopyMatching", st, q, (uintptr_t)__builtin_return_address(0));
	return st;
}

static int
bth_SecItemDelete(const void *q)
{
	int st = bth_r_del(q);
	bth_sec_log("SecItemDelete", st, q, (uintptr_t)__builtin_return_address(0));
	return st;
}

static int
bth_SecItemUpdate(const void *q, const void *a)
{
	int st = bth_r_upd(q, a);
	bth_sec_log("SecItemUpdate", st, q, (uintptr_t)__builtin_return_address(0));
	return st;
}

static int
bth_MKBDeviceUnlockedSinceBoot(void)
{
	static int n;
	int r = bth_r_mkb();
	if (n++ < 6) {
		bth_log("MKBDeviceUnlockedSinceBoot", r);
	}
	return r;
}

static void
bth_watch_keychain(uintptr_t slide)
{
	void *sec = dlopen("/System/Library/Frameworks/Security.framework/Security", 1);
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
	void *mkb = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", 1);
	if (sec == NULL || cf == NULL) {
		bth_log("Security/CoreFoundation not found: no keychain log", 0);
		return;
	}
	bth_cfget = (const void *(*)(const void *, const void *))dlsym(cf, "CFDictionaryGetValue");
	bth_cfstr = (const void *(*)(const void *, const char *, unsigned))dlsym(cf, "CFStringCreateWithCString");
	bth_cfcstr = (int (*)(const void *, char *, long, unsigned))dlsym(cf, "CFStringGetCString");
	bth_cftypeid = (unsigned long (*)(const void *))dlsym(cf, "CFGetTypeID");
	{
		unsigned long (*st)(void) = (unsigned long (*)(void))dlsym(cf, "CFStringGetTypeID");
		bth_strtype = st ? st() : 0;
	}
	bth_r_add = (int (*)(const void *, const void **))dlsym(sec, "SecItemAdd");
	bth_r_copy = (int (*)(const void *, const void **))dlsym(sec, "SecItemCopyMatching");
	bth_r_del = (int (*)(const void *))dlsym(sec, "SecItemDelete");
	bth_r_upd = (int (*)(const void *, const void *))dlsym(sec, "SecItemUpdate");
	bth_swap(BTH_GOT_SECADD + slide, (const void *)bth_r_add, (const void *)bth_SecItemAdd, "SecItemAdd GOT slot not swapped");
	bth_swap(BTH_GOT_SECCOPY + slide, (const void *)bth_r_copy, (const void *)bth_SecItemCopyMatching, "SecItemCopyMatching GOT slot not swapped");
	bth_swap(BTH_GOT_SECDEL + slide, (const void *)bth_r_del, (const void *)bth_SecItemDelete, "SecItemDelete GOT slot not swapped");
	bth_swap(BTH_GOT_SECUPD + slide, (const void *)bth_r_upd, (const void *)bth_SecItemUpdate, "SecItemUpdate GOT slot not swapped");
	if (mkb) {
		bth_r_mkb = (int (*)(void))dlsym(mkb, "MKBDeviceUnlockedSinceBoot");
		if (bth_r_mkb) {
			bth_swap(BTH_GOT_MKBUNLOCK + slide, (const void *)bth_r_mkb, (const void *)bth_MKBDeviceUnlockedSinceBoot,
			    "MKBDeviceUnlockedSinceBoot GOT slot not swapped");
		}
	}
	bth_log("keychain calls watched", 1);
}

/*
 * 12-02 (diagnosis, user present, full radio OK): bluetoothd's OI stack says WHY its HCI init fails
 * ("HCI initialization failed", "Stack_Init failed", "... %!") only through os_log, which this port's
 * console does not show.  Its GOT slots for _os_log_impl/_error/_fault and os_log_type_enabled are
 * swapped: default/error/fault messages are copied to stderr (console "tee bluetoothd") with their
 * format and arguments, then passed to the real function.  Arguments not marked public (strings,
 * objects) are printed as <private>, so device addresses never reach the console.  At most
 * BTH_OSLOG_MAX lines per process, after that only messages whose format holds "fail"/"rror".
 */
#define BTH_GOT_OSLOG_ERR   0x1007f5428UL
#define BTH_GOT_OSLOG_FAULT 0x1007f5430UL
#define BTH_GOT_OSLOG       0x1007f5438UL
#define BTH_GOT_OSLOG_EN    0x1007f6070UL
#define BTH_OSLOG_MAX       3000
typedef void (*bth_oslog_fn)(void *, void *, unsigned char, const char *, const unsigned char *, unsigned int);
static bth_oslog_fn bth_r_oslog, bth_r_oslog_err, bth_r_oslog_fault;
static int (*bth_r_oslog_en)(void *, unsigned char);
static const void *(*bth_cfdesc)(const void *);
static int bth_oslog_n;

static int
bth_has(const char *s, const char *w)
{
	size_t i, j;
	for (i = 0; s[i]; i++) {
		for (j = 0; w[j] && s[i + j] == w[j]; j++) {
		}
		if (!w[j]) {
			return 1;
		}
	}
	return 0;
}

static void
bth_oslog_print(const char *kind, const char *fmt, const unsigned char *b, unsigned int size)
{
	unsigned int off = 2, k, n;
	if (fmt == NULL || bth_has(fmt, "PowerManager power state is")) {
		return;
	}
	if (bth_oslog_n >= BTH_OSLOG_MAX && !bth_has(fmt, "fail") && !bth_has(fmt, "rror") && !bth_has(fmt, "Fail")) {
		return;
	}
	bth_oslog_n++;
	fprintf(stderr, "A8 BTH OSLOG %s: %.300s", kind, fmt);
	n = (b != NULL && size >= 2) ? b[1] : 0;
	for (k = 0; k < n && off + 2 <= size; k++) {
		unsigned char d = b[off], sz = b[off + 1];
		const unsigned char *v = b + off + 2;
		unsigned int type = d >> 4;
		int pub = (d & 2) != 0, priv = (d & 1) != 0;
		if (off + 2 + sz > size) {
			break;
		}
		if (type == 0 && !priv) {               /* scalar */
			unsigned long long x = 0;
			unsigned int i;
			for (i = 0; i < sz && i < 8; i++) {
				x |= (unsigned long long)v[i] << (8 * i);
			}
			fprintf(stderr, " | %lld (0x%llx)", sz == 4 ? (long long)(int)x : (long long)x, x);
		} else if (type == 2 && pub && sz == 8) {       /* C string */
			const char *str = *(const char * const *)v;
			fprintf(stderr, " | \"%.200s\"", str ? str : "(null)");
		} else if (type == 4 && pub && sz == 8 && bth_cfdesc && bth_cfcstr) {  /* object */
			const void *o = *(const void * const *)v, *ds = o ? bth_cfdesc(o) : NULL;
			char tmp[200];
			if (ds && bth_cfcstr(ds, tmp, sizeof(tmp), 0x08000100)) {
				fprintf(stderr, " | @\"%s\"", tmp);
			} else {
				fprintf(stderr, " | @?");
			}
		} else {
			fprintf(stderr, " | <private>");
		}
		off += 2 + sz;
	}
	fprintf(stderr, "\n");
}

static void
bth_oslog(void *dso, void *log, unsigned char t, const char *f, const unsigned char *b, unsigned int s)
{
	bth_oslog_print("default", f, b, s);
	bth_r_oslog(dso, log, t, f, b, s);
}

static void
bth_oslog_err(void *dso, void *log, unsigned char t, const char *f, const unsigned char *b, unsigned int s)
{
	bth_oslog_print("ERROR", f, b, s);
	bth_r_oslog_err(dso, log, t, f, b, s);
}

static void
bth_oslog_fault(void *dso, void *log, unsigned char t, const char *f, const unsigned char *b, unsigned int s)
{
	bth_oslog_print("FAULT", f, b, s);
	bth_r_oslog_fault(dso, log, t, f, b, s);
}

static int
bth_oslog_en(void *log, unsigned char t)
{
	if (t == 0 || t == 0x10 || t == 0x11) {   /* default, error, fault: always (copied to stderr) */
		return 1;
	}
	return bth_r_oslog_en(log, t);
}

static void
bth_watch_oslog(uintptr_t slide)
{
	void *sys = dlopen("/usr/lib/libSystem.B.dylib", 1);
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
	if (sys == NULL) {
		bth_log("libSystem not opened: no os_log copy", 0);
		return;
	}
	bth_r_oslog = (bth_oslog_fn)dlsym(sys, "_os_log_impl");
	bth_r_oslog_err = (bth_oslog_fn)dlsym(sys, "_os_log_error_impl");
	bth_r_oslog_fault = (bth_oslog_fn)dlsym(sys, "_os_log_fault_impl");
	bth_r_oslog_en = (int (*)(void *, unsigned char))dlsym(sys, "os_log_type_enabled");
	if (cf) {
		bth_cfdesc = (const void *(*)(const void *))dlsym(cf, "CFCopyDescription");
		if (bth_cfcstr == NULL) {
			bth_cfcstr = (int (*)(const void *, char *, long, unsigned))dlsym(cf, "CFStringGetCString");
		}
	}
	if (!bth_r_oslog || !bth_r_oslog_err || !bth_r_oslog_fault || !bth_r_oslog_en) {
		bth_log("os_log functions not found: no os_log copy", 0);
		return;
	}
	bth_swap(BTH_GOT_OSLOG + slide, (const void *)bth_r_oslog, (const void *)bth_oslog, "_os_log_impl GOT slot not swapped");
	bth_swap(BTH_GOT_OSLOG_ERR + slide, (const void *)bth_r_oslog_err, (const void *)bth_oslog_err, "_os_log_error_impl GOT slot not swapped");
	bth_swap(BTH_GOT_OSLOG_FAULT + slide, (const void *)bth_r_oslog_fault, (const void *)bth_oslog_fault, "_os_log_fault_impl GOT slot not swapped");
	bth_swap(BTH_GOT_OSLOG_EN + slide, (const void *)bth_r_oslog_en, (const void *)bth_oslog_en, "os_log_type_enabled GOT slot not swapped");
	bth_log("os_log copied to stderr", 1);
}

__attribute__((constructor))
static void
bth_init(void)
{
	unsigned int i, n = _dyld_image_count();

	for (i = 0; i < n; i++) {
		const unsigned int *mh = _dyld_get_image_header(i);
		const void **slot;
		uintptr_t page;

		if (mh == NULL || mh[3] != BTH_MH_EXECUTE) {
			continue;
		}
		if (!bth_ends_with(_dyld_get_image_name(i), BTH_PROGRAM)) {
			bth_log("loaded; not /usr/sbin/bluetoothd, nothing changed", (int)i);
			return;
		}
		slot = (const void **)(BTH_GOT_MG + (uintptr_t)_dyld_get_image_vmaddr_slide(i));
		if (*slot != (const void *)MGIsDeviceOneOfType) {
			bth_log("GOT slot does not hold MGIsDeviceOneOfType (other build?): nothing changed", 0);
			return;
		}
		page = (uintptr_t)slot & ~(BTH_PAGE - 1);
		if (mprotect((void *)page, BTH_PAGE, 3 /* READ|WRITE */) != 0) {
			bth_log("mprotect RW failed: nothing changed", 0);
			return;
		}
		*slot = (const void *)bth_MGIsDeviceOneOfType;
		(void)mprotect((void *)page, BTH_PAGE, 1 /* READ */);
		bth_log("GOT slot for MGIsDeviceOneOfType swapped", 1);
		bth_watch_objc_exceptions();
		bth_watch_keychain((uintptr_t)_dyld_get_image_vmaddr_slide(i));
		bth_base = (uintptr_t)mh;
		bth_swap(BTH_GOT_EXIT + (uintptr_t)_dyld_get_image_vmaddr_slide(i), (const void *)exit,
		    (const void *)bth_exit, "exit GOT slot not swapped");
		bth_swap(BTH_GOT_EXIT_ + (uintptr_t)_dyld_get_image_vmaddr_slide(i), (const void *)_exit,
		    (const void *)bth_exit_, "_exit GOT slot not swapped");
		bth_swap(BTH_GOT_SOCKET + (uintptr_t)_dyld_get_image_vmaddr_slide(i), (const void *)socket,
		    (const void *)bth_socket, "socket GOT slot not swapped");
		bth_swap(BTH_GOT_CONNECT + (uintptr_t)_dyld_get_image_vmaddr_slide(i), (const void *)connect,
		    (const void *)bth_connect, "connect GOT slot not swapped");
		bth_swap(BTH_GOT_IOCTL + (uintptr_t)_dyld_get_image_vmaddr_slide(i), (const void *)ioctl,
		    (const void *)bth_ioctl, "ioctl GOT slot not swapped");
		bth_watch_oslog((uintptr_t)_dyld_get_image_vmaddr_slide(i));
		return;
	}
	bth_log("loaded; no main executable found", 0);
}
