/*
 * a8-t1-probe (P12b rotation test T1, 12-01): loaded into SpringBoard by the
 * kernel's jtexecinject.  research/p12b-orientation-bkd.md: SpringBoard asks
 * backboardd for orientation events when its ivar _wantsOrientationEvents is
 * YES (set at scene setup, then = backlight factor != 0 on every backlight
 * animation).  Every 10 s for 30 min this prints the ivar to stderr ("tee
 * SpringBoard" shows it) and, if it is NO, calls
 * -[SpringBoard setWantsOrientationEvents:YES logMessage:@"a8 T1"].
 * Rotation then works -> the backlight factor is the cause; it does not ->
 * look at backboardd (pidForBundleID).  Nothing else is touched.
 */
/* No SDK headers (as userspace/jackpotlte-fix): the few declarations needed. */
typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef struct objc_ivar *Ivar;
typedef signed char BOOL;
#define nil ((id)0)
#define NULL ((void *)0)
#define YES ((BOOL)1)
typedef unsigned long size_t;
typedef long ptrdiff_t;
typedef unsigned long long uint64_t;
typedef struct dispatch_source_s *dispatch_source_t;
typedef struct dispatch_queue_s *dispatch_queue_t;
typedef const struct dispatch_source_type_s *dispatch_source_type_t;
typedef uint64_t dispatch_time_t;
typedef struct __sFILE FILE;
extern FILE *__stderrp;
#define stderr __stderrp
extern int fprintf(FILE *, const char *, ...);
extern const char *getprogname(void);
extern int strcmp(const char *, const char *);
extern Class objc_getClass(const char *);
extern SEL sel_registerName(const char *);
extern void objc_msgSend(void);
extern Class object_getClass(id);
extern const char *class_getName(Class);
extern Ivar class_getInstanceVariable(Class, const char *);
extern ptrdiff_t ivar_getOffset(Ivar);
extern BOOL class_respondsToSelector(Class, SEL);
extern const struct dispatch_source_type_s _dispatch_source_type_timer;
#define DISPATCH_SOURCE_TYPE_TIMER (&_dispatch_source_type_timer)
extern struct dispatch_queue_s _dispatch_main_q;
#define dispatch_get_main_queue() (&_dispatch_main_q)
#define DISPATCH_TIME_NOW 0ull
#define NSEC_PER_SEC 1000000000ull
extern dispatch_source_t dispatch_source_create(dispatch_source_type_t, unsigned long, unsigned long, dispatch_queue_t);
extern void dispatch_source_set_timer(dispatch_source_t, dispatch_time_t, uint64_t, uint64_t);
extern dispatch_time_t dispatch_time(dispatch_time_t, long long);
extern void dispatch_set_context(void *, void *);
extern void dispatch_source_set_event_handler_f(dispatch_source_t, void (*)(void *));
extern void dispatch_resume(void *);
extern void dispatch_source_cancel(dispatch_source_t);

static int ticks;

static void tick(void *ctx)
{
	dispatch_source_t t = ctx;
	Class ua = objc_getClass("UIApplication");
	id app = ua ? ((id (*)(Class, SEL))(void *)objc_msgSend)(ua, sel_registerName("sharedApplication")) : nil;
	if (app == nil) {
		fprintf(stderr, "A8T1: no UIApplication yet\n");
		return;
	}
	Ivar iv = class_getInstanceVariable(object_getClass(app), "_wantsOrientationEvents");
	if (iv == NULL) {
		fprintf(stderr, "A8T1: %s has no _wantsOrientationEvents; stopping\n",
		    class_getName(object_getClass(app)));
		dispatch_source_cancel(t);
		return;
	}
	unsigned char want = *((unsigned char *)(void *)app + ivar_getOffset(iv));
	SEL set = sel_registerName("setWantsOrientationEvents:logMessage:");
	fprintf(stderr, "A8T1: tick %d: %s _wantsOrientationEvents %u\n", ticks,
	    class_getName(object_getClass(app)), want);
	if (!want && class_respondsToSelector(object_getClass(app), set)) {
		((void (*)(id, SEL, BOOL, id))(void *)objc_msgSend)(app, set, YES, ((id (*)(Class, SEL, const char *))(void *)objc_msgSend)(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "a8 T1"));
		fprintf(stderr, "A8T1: set YES\n");
	}
	if (++ticks >= 180) {
		dispatch_source_cancel(t);
	}
}

__attribute__((constructor)) static void a8t1_init(void)
{
	const char *p = getprogname();
	if (p == NULL || strcmp(p, "SpringBoard") != 0) {
		return;
	}
	fprintf(stderr, "A8T1: loaded into SpringBoard\n");
	dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_main_queue());
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC),
	    10 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_set_context(t, (void *)t);
	dispatch_source_set_event_handler_f(t, tick);
	dispatch_resume(t);
}
