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
 * How: a thread started from the constructor waits (0.5 ms steps, at most 120 s)
 * for locationd's own dispatch_once to finish computing the caps, then clears bit 6
 * of the cached value.  Nothing is called inside locationd; code words at the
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
	volatile long *pred = (volatile long *)(LOCH_PRED + slide);
	volatile u64 *caps = (volatile u64 *)(LOCH_CAPS + slide);
	unsigned int n;

	for (n = 0; n < 240000 && *pred != ~0L; n++) {
		usleep(500);
	}
	if (*pred != ~0L) {
		loch_log("caps never computed in 120 s, nothing changed", 0, 0);
		return 0;
	}
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	{
		u64 before = *caps;
		*caps = before & ~LOCH_BIT_AOO;
		__atomic_thread_fence(__ATOMIC_RELEASE);
		loch_log((before & LOCH_BIT_AOO) ? "motion caps bit 6 (AOP orientation) cleared after polls"
		    : "motion caps bit 6 already clear after polls", before, (u64)n);
	}
	return 0;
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
		if (pthread_create(&t, 0, loch_wait, (void *)slide) != 0) {
			loch_log("pthread_create failed, hook off", slide, 0);
			return;
		}
		pthread_detach(t);
		loch_log("armed, slide / caps now", slide, *(volatile u64 *)(LOCH_CAPS + slide));
		return;
	}
	loch_log("not locationd, hook off", c, 0);
}
