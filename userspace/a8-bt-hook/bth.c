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
bth_ioctl(int fd, unsigned long req, void *arg)
{
	int r = ioctl(fd, req, arg), e = *__error();

	if (req == 0xc0644e03UL && bth_netlog++ < 12) {   /* CTLIOCGINFO { id, name[96] } */
		fprintf(stderr, "A8 BTH: CTLIOCGINFO(%.96s) = %d errno %d\n", (const char *)arg + 4, r, r < 0 ? e : 0);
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
		fprintf(stderr, "A8 BTH: connect(AF_SYSTEM, len %u) = %d errno %d\n", len, r, r < 0 ? e : 0);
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
		return;
	}
	bth_log("loaded; no main executable found", 0);
}
