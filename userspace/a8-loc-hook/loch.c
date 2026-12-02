/*
 * a8-loc-hook (12-02, user approval 12-02 route A: locationd, test boots only,
 * never promoted without the user).  Loaded into locationd by the kernel's
 * jtexecinject.
 *
 * With the iPhone X product-id (ADT /product/product-id, slots 0278+) locationd's
 * hardware type is 103 and its motion caps (queryMotionCaps 0x1003b6944, cached at
 * 0x101cdf360 behind the dispatch_once 0x101cdf358, getter 0x1003b5670) have bit 6
 * set: "AOP orientation" (AOO).  Then CLOrientationNotifier wants a ready-made
 * orientation from Apple's motion coprocessor through the AppleSPULib plug-in
 * (type 7ACF5332-1A35-4893-87CB-BA64E1887FAE), which this phone does not have, so
 * the screen never rotates.  With bit 6 clear locationd works orientation out
 * itself from the accelerometer (CLOrientationDetector, 10 Hz), as on phones
 * without that coprocessor feature.
 *
 * How (v2, 12-02 night): try 41 showed that clearing the bit after locationd computed
 * it (~10 s in) is too late: CLOrientationNotifier had already chosen the AOP path
 * (CMDeviceOrientationManager stayed "Ambiguous").  So the constructor, before any
 * locationd code runs, stores the type-103 caps with bit 6 clear into the cache and
 * marks the dispatch_once done; queryMotionCaps (0x1003b6944) is a pure switch on the
 * hardware type, so nothing else is skipped.  This hook is only injected on slots with
 * the D22 product-id (type 103); a thread then waits for locationd's own hardware type
 * (once 0x101cdf0f0, value 0x101cdf0e8) and logs it, and says so if it is not 103.  Nothing is called inside locationd; code words at the
 * getter and at the once function are checked first, and on any mismatch the hook
 * does nothing.  Log lines "A8 LOCH:" go to locationd's stderr (console "tee locationd").
 */
typedef unsigned long uintptr_t;
typedef unsigned long size_t;
typedef unsigned long long u64;
typedef struct __sFILE FILE;
extern FILE *__stderrp;
extern FILE *__stdoutp;
extern int fprintf(FILE *, const char *, ...);
extern int fflush(FILE *);
extern size_t strlen(const char *);
extern int strcmp(const char *, const char *);
extern unsigned int _dyld_image_count(void);
extern const char *_dyld_get_image_name(unsigned int);
extern long _dyld_get_image_vmaddr_slide(unsigned int);
extern int usleep(unsigned int);
typedef struct _opaque_pthread_t *pthread_t;
extern int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_detach(pthread_t);

#define LOCH_PROGRAM   "/usr/libexec/locationd"
#define LOCH_ONCE_FN   0x1003b6900UL    /* computes the caps, stores 0x101cdf360 */
#define LOCH_GETTER    0x1003b5670UL    /* CLPlatformInfo motion caps getter */
#define LOCH_PRED      0x101cdf358UL    /* its dispatch_once predicate (__bss) */
#define LOCH_CAPS      0x101cdf360UL    /* the cached caps (__bss) */
#define LOCH_BIT_AOO   (1ULL << 6)
#define LOCH_HW_PRED   0x101cdf0f0UL    /* hardware-type dispatch_once predicate */
#define LOCH_HW_TYPE   0x101cdf0e8UL    /* hardware type (u32) */
#define LOCH_CAPS_103  0x1216014dfa30cfeULL     /* queryMotionCaps for type 103 (try 39/40 log) */

static const unsigned int loch_once_words[4] = { 0xa9bf7bfd, 0x910003fd, 0xb000c948, 0xf9407108 };
static const unsigned int loch_getter_words[6] = { 0xa9bf7bfd, 0x910003fd, 0xd000c948, 0xf941ad08, 0xb100051f, 0x540000a1 };

static void
loch_log(const char *what, u64 a, u64 b)
{
	fprintf(__stderrp, "A8 LOCH: %s (0x%llx 0x%llx)\n", what, a, b);
	fflush(__stderrp);
}

static int
loch_words(uintptr_t at, const unsigned int *w, int n)
{
	int i;
	for (i = 0; i < n; i++) {
		if (((const unsigned int *)at)[i] != w[i]) {
			return 0;
		}
	}
	return 1;
}

static void *
loch_wait(void *arg)
{
	uintptr_t slide = (uintptr_t)arg;
	volatile long *pred = (volatile long *)(LOCH_HW_PRED + slide);
	unsigned int n, hw;

	for (n = 0; n < 240000 && *pred != ~0L; n++) {
		usleep(500);
	}
	if (*pred != ~0L) {
		loch_log("hardware type not computed in 120 s", 0, 0);
		return 0;
	}
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	hw = *(volatile unsigned int *)(LOCH_HW_TYPE + slide);
	loch_log(hw == 103 ? "hardware type 103 as assumed; caps now" : "WARNING hardware type is NOT 103; caps now",
	    hw, *(volatile u64 *)(LOCH_CAPS + slide));
	return 0;
}

/*
 * v3 (12-02 night): the client side too.  CoreMotion (in every process that uses it) has its own
 * motion caps, getter 0x1919c14e0, once 0x1e1f32fa8, value 0x1e1f32fb0 (iOS 16.7 cache VAs,
 * same type-103 value).  With bit 6 set there, backboardd's CMDeviceOrientationManager asks the
 * AOP for orientation and the screen never turns, even though locationd now works it out
 * (a8orient 12-02: clearing bit 6 in its own process gave LandscapeLeft at once under "ssp tilt").
 * Loaded into backboardd too (jtexecinject .../var/loch.dylib,locationd,backboardd), the
 * constructor presets CoreMotion's cache the same way: code words checked, only before the once
 * ran.  The value is the type-103 one, so this hook belongs only on slots with the D22
 * product-id (it does not check that itself).
 */
#define LOCH_CM_GETTER  0x1919c14e0UL
#define LOCH_CM_PRED    0x1e1f32fa8UL
#define LOCH_CM_CAPS    0x1e1f32fb0UL
static const unsigned int loch_cm_words[6] = { 0xa9bf7bfd, 0x910003fd, 0xb0282b88, 0xf947d508, 0xb100051f, 0x540000a1 };

static void
loch_coremotion(void)
{
	unsigned int i, c = _dyld_image_count();
	uintptr_t slide = 0;
	int found = 0;

	for (i = 0; i < c; i++) {
		const char *nm = _dyld_get_image_name(i);
		if (nm && strcmp(nm, "/usr/lib/system/libsystem_c.dylib") == 0) {
			slide = (uintptr_t)_dyld_get_image_vmaddr_slide(i);
			found = 1;
			break;
		}
	}
	if (!found) {
		loch_log("backboardd: shared cache slide not found, hook off", 0, 0);
		return;
	}
	if (!loch_words(LOCH_CM_GETTER + slide, loch_cm_words, 6)) {
		loch_log("backboardd: CoreMotion code differs from 16.7 RE, hook off", slide, 0);
		return;
	}
	if (*(volatile long *)(LOCH_CM_PRED + slide) != 0) {
		loch_log("backboardd: CoreMotion caps once already started, hook off", slide,
		    *(volatile u64 *)(LOCH_CM_PRED + slide));
		return;
	}
	*(volatile u64 *)(LOCH_CM_CAPS + slide) = LOCH_CAPS_103 & ~LOCH_BIT_AOO;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*(volatile long *)(LOCH_CM_PRED + slide) = ~0L;
	loch_log("backboardd: CoreMotion caps preset (type 103, bit 6 clear)", slide, LOCH_CAPS_103 & ~LOCH_BIT_AOO);
}

__attribute__((constructor)) static void
loch_init(void)
{
	unsigned int i, c = _dyld_image_count();
	const size_t pl = sizeof(LOCH_PROGRAM) - 1;
	pthread_t t;

	for (i = 0; i < c; i++) {
		const char *nm = _dyld_get_image_name(i);
		size_t l = nm ? strlen(nm) : 0;
		uintptr_t slide;
		if (l < pl || strcmp(nm + l - pl, LOCH_PROGRAM) != 0) {
			continue;
		}
		slide = (uintptr_t)_dyld_get_image_vmaddr_slide(i);
		if (!loch_words(LOCH_ONCE_FN + slide, loch_once_words, 4) ||
		    !loch_words(LOCH_GETTER + slide, loch_getter_words, 6)) {
			loch_log("locationd code differs from 16.x RE, hook off", slide, 0);
			return;
		}
		if (*(volatile long *)(LOCH_PRED + slide) != 0) {
			loch_log("caps once already started, hook off", slide, *(volatile u64 *)(LOCH_PRED + slide));
			return;
		}
		*(volatile u64 *)(LOCH_CAPS + slide) = LOCH_CAPS_103 & ~LOCH_BIT_AOO;
		__atomic_thread_fence(__ATOMIC_RELEASE);
		*(volatile long *)(LOCH_PRED + slide) = ~0L;
		loch_log("caps preset before main (type 103, bit 6 AOP orientation clear)", slide,
		    LOCH_CAPS_103 & ~LOCH_BIT_AOO);
		if (pthread_create(&t, 0, loch_wait, (void *)slide) == 0) {
			pthread_detach(t);
		}
		return;
	}
	{
		unsigned int k;
		/* the main executable is the image whose name ends in /usr/libexec/backboardd */
		for (k = 0; k < c; k++) {
			const char *nm = _dyld_get_image_name(k);
			size_t l = nm ? strlen(nm) : 0;
			if (l >= 23 && strcmp(nm + l - 23, "/usr/libexec/backboardd") == 0) {
				loch_coremotion();
				return;
			}
		}
	}
	loch_log("not locationd or backboardd, hook off", c, 0);
}
