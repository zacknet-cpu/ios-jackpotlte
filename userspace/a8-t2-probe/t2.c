/*
 * a8-t2-probe (P12b rotation test T2, 12-01): loaded into backboardd by jtexecinject.
 * T1 (try 54) showed SpringBoard's _wantsOrientationEvents = 1 the whole time, so the block is
 * in backboardd: research/p12b-orientation-bkd.md Q2 (BKAccelerometerInterface _updateSettings
 * -> setOrientationEventsEnabled:, systemApp client needs pidForBundleID >= 1). Every 10 s for
 * 10 min it prints -[BKAccelerometerInterface description] (clients, eventsEnabled) and the
 * BKOrientationManager description to stderr ("tee backboardd"). Reads only.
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

static void
say(const char *what, const char *cls)
{
	Class c = objc_getClass(cls);
	if (c == 0) {
		fprintf(stderr, "A8T2: %s: no class %s\n", what, cls);
		return;
	}
	SEL shared = sel_registerName("sharedInstance");
	id o = class_respondsToSelector(object_getClass((id)c), shared) ?
	    ((id (*)(Class, SEL))(void *)objc_msgSend)(c, shared) : nil;
	if (o == nil) {
		fprintf(stderr, "A8T2: %s: %s has no sharedInstance\n", what, cls);
		return;
	}
	id d = ((id (*)(id, SEL))(void *)objc_msgSend)(o, sel_registerName("description"));
	const char *s = d ? ((const char *(*)(id, SEL))(void *)objc_msgSend)(d, sel_registerName("UTF8String")) : 0;
	fprintf(stderr, "A8T2: tick %d %s: %s\n", ticks, what, s ? s : "(null)");
}

static void
tick(void *ctx)
{
	dispatch_source_t t = ctx;
	say("accel", "BKAccelerometerInterface");
	say("orient", "BKOrientationManager");
	if (++ticks >= 60) {
		dispatch_source_cancel(t);
	}
}

__attribute__((constructor)) static void a8t2_init(void)
{
	const char *p = getprogname();
	if (p == NULL || strcmp(p, "backboardd") != 0) {
		return;
	}
	fprintf(stderr, "A8T2: loaded into backboardd\n");
	dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), 10 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_set_context(t, (void *)t);
	dispatch_source_set_event_handler_f(t, tick);
	dispatch_resume(t);
}
