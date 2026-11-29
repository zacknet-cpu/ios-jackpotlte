/*
 * a8mtl: P13 phase 3 smoke test. Runs AV1SW's BlitLumaKernel_Uint through Metal.framework
 * (MTLCreateSystemDefaultDevice -> JackpotlteMetal, registered by libjackpotlte-fix v18i when
 * "a8mtl" is a line of /private/var/mobile/Library/a8metal/processes) and checks every output
 * texel: dst = (uint16)(src << shift), shift = kBitDepth == 8 ? 0 : 16 - kBitDepth.
 * Plain C over objc_msgSend (the PC's SDK copy has no framework headers), built like
 * userspace/jackpotlte-fix: clang + ld64.lld + small .tbd stubs (build.sh here).
 * Installed as /private/var/mobile/Library/a8air/a8mtl.app/a8mtl: the kernel inserts the fix
 * library only into programs with ".app/" in their path (kern_exec.c, a8fix=1).
 *   a8mtl [METALLIB] [BITDEPTH] | a8mtl render | a8mtl stress [FRAMES] [DRAWS]
 */
typedef void *id;
typedef void *SEL;
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger w, h, d; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;

extern id objc_getClass(const char *name);
extern SEL sel_registerName(const char *name);
extern void objc_msgSend(void);
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);
extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *name);
extern int snprintf(char *buf, unsigned long size, const char *fmt, ...);
extern long write(int fd, const void *buf, unsigned long n);
extern int atoi(const char *s);

#define S(n) sel_registerName(n)
#define P(...) do { char b_[600]; int n_ = snprintf(b_, sizeof(b_), __VA_ARGS__); \
	if (n_ > 0) write(1, b_, (unsigned long)(n_ < (int)sizeof(b_) ? n_ : (int)sizeof(b_) - 1)); } while (0)

#define MTLDataTypeUInt        33
#define MTLPixelFormatR16Uint  23

static const char *
desc(id obj)
{
	const char *(*m_s)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id (*m0)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	return obj ? m_s(m0(obj, S("description")), S("UTF8String")) : "(no error)";
}

static int abs_i(int v) { return v < 0 ? -v : v; }

/* a8mtl render (11-29, P13 phase 3 item 3): a full-screen triangle through a vertex + fragment
 * pipeline compiled from source at run time (newLibraryWithSource:), into a 4x4 RGBA8 target;
 * the fragment colour is (pos.x / 4, pos.y / 4, 0, 1), so every pixel proves the rasterisation:
 * R = (x + 0.5) / 4 * 255, G = (y + 0.5) / 4 * 255, B = 0, A = 255 (+-1). */
static const char *render_src =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 pos [[position]]; };\n"
    "vertex V vs(uint vid [[vertex_id]]) {\n"
    "  float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
    "  V o; o.pos = float4(p[vid], 0.0, 1.0); return o; }\n"
    "fragment float4 fs(V in [[stage_in]]) {\n"
    "  return float4(in.pos.x / 4.0, in.pos.y / 4.0, 0.0, 1.0); }\n";

typedef struct { double r, g, b, a; } MTLClearColor;

static int
render_test(id dev)
{
	id (*m0)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*m_c)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	id (*m_o)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
	id (*m_ooe)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id (*m_oe)(id, SEL, id, id *) = (id (*)(id, SEL, id, id *))objc_msgSend;
	id (*m_u_o)(id, SEL, NSUInteger) = (id (*)(id, SEL, NSUInteger))objc_msgSend;
	void (*m_u)(id, SEL, NSUInteger) = (void (*)(id, SEL, NSUInteger))objc_msgSend;
	id (*m_td)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char) =
	    (id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char))objc_msgSend;
	void (*m_cc)(id, SEL, MTLClearColor) = (void (*)(id, SEL, MTLClearColor))objc_msgSend;
	void (*m_draw)(id, SEL, NSUInteger, NSUInteger, NSUInteger) =
	    (void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))objc_msgSend;
	void (*m_get)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger) =
	    (void (*)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger))objc_msgSend;
	NSInteger (*m_i)(id, SEL) = (NSInteger (*)(id, SEL))objc_msgSend;

	id err = 0;
	id src = m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), render_src);
	id lib = m_ooe(dev, S("newLibraryWithSource:options:error:"), src, 0, &err);
	if (!lib) {
		P("a8mtl: render: newLibraryWithSource failed: %s\n", desc(err));
		return 3;
	}
	id vf = m_o(lib, S("newFunctionWithName:"), m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), "vs"));
	id ff = m_o(lib, S("newFunctionWithName:"), m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), "fs"));
	if (!vf || !ff) {
		P("a8mtl: render: functions missing (vs %p fs %p)\n", vf, ff);
		return 4;
	}
	id pd = m0(m0(objc_getClass("MTLRenderPipelineDescriptor"), S("alloc")), S("init"));
	m_o(pd, S("setVertexFunction:"), vf);
	m_o(pd, S("setFragmentFunction:"), ff);
	id ca0 = m_u_o(m0(pd, S("colorAttachments")), S("objectAtIndexedSubscript:"), 0);
	m_u(ca0, S("setPixelFormat:"), 70);        /* MTLPixelFormatRGBA8Unorm */
	err = 0;
	id ps = m_oe(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
	if (!ps) {
		P("a8mtl: render: pipeline failed: %s\n", desc(err));
		return 5;
	}
	P("a8mtl: render: library from source, pipeline made\n");
	id td = m_td(objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), 70, 4, 4, 0);
	m_u(td, S("setUsage:"), 5);             /* RenderTarget | ShaderRead */
	m_u(td, S("setStorageMode:"), 0);
	id tex = m_o(dev, S("newTextureWithDescriptor:"), td);
	id rpd = m0(objc_getClass("MTLRenderPassDescriptor"), S("renderPassDescriptor"));
	id rca = m_u_o(m0(rpd, S("colorAttachments")), S("objectAtIndexedSubscript:"), 0);
	m_o(rca, S("setTexture:"), tex);
	m_u(rca, S("setLoadAction:"), 2);       /* Clear */
	m_u(rca, S("setStoreAction:"), 1);      /* Store */
	MTLClearColor cc = { 0, 0, 1, 1 };
	m_cc(rca, S("setClearColor:"), cc);
	id q = m0(dev, S("newCommandQueue"));
	id cb = m0(q, S("commandBuffer"));
	id enc = m_o(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	if (!enc) {
		P("a8mtl: render: no render encoder\n");
		return 6;
	}
	m_o(enc, S("setRenderPipelineState:"), ps);
	m_draw(enc, S("drawPrimitives:vertexStart:vertexCount:"), 3, 0, 3);
	m0(enc, S("endEncoding"));
	m0(cb, S("commit"));
	m0(cb, S("waitUntilCompleted"));
	id cberr = m0(cb, S("error"));
	P("a8mtl: render: command buffer status %ld%s%s\n", (long)m_i(cb, S("status")),
	    cberr ? ", error " : "", cberr ? desc(cberr) : "");
	unsigned char px[4 * 4 * 4];
	for (int i = 0; i < 64; i++)
		px[i] = 0xee;
	MTLRegion r = { { 0, 0, 0 }, { 4, 4, 1 } };
	m_get(tex, S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, 16, r, 0);
	int bad = 0;
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++) {
			unsigned char *p = px + (y * 4 + x) * 4;
			int wr = (int)((x + 0.5) / 4.0 * 255.0 + 0.5), wg = (int)((y + 0.5) / 4.0 * 255.0 + 0.5);
			int ok = abs_i(p[0] - wr) <= 1 && abs_i(p[1] - wg) <= 1 && p[2] <= 1 && p[3] >= 254;
			if (!ok)
				bad++;
			P("a8mtl:   (%d,%d) %3u %3u %3u %3u (want %3d %3d 0 255)%s\n", x, y, p[0], p[1], p[2], p[3],
			    wr, wg, ok ? "" : "  <-- differs");
		}
	P("a8mtl: render %s (%d of 16 pixels differ)\n", bad ? "FAIL" : "PASS", bad);
	return bad ? 1 : 0;
}

/* a8mtl stress [FRAMES] [DRAWS] (11-29, P13 queue item 6): many draws per frame and many
 * frames. An 8x8 RGBA8 target; draw k (k < DRAWS <= 64) covers pixel (k % 8, k / 8) with a
 * quad (triangle strip) whose colour comes from per-draw bytes (setVertexBytes for the cell,
 * setFragmentBytes for k and the frame): ((4k + frame) & 255, k, frame & 255, 255); the rest
 * keep the clear colour (0,0,0,0). Phase 1: FRAMES frames, one command buffer each, waited
 * for and every pixel checked. Phase 2: FRAMES frames with three in flight on a ring of three
 * textures (commit without waiting, check each one when its slot comes round again). */
static const char *stress_src =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 pos [[position]]; };\n"
    "vertex V svs(uint vid [[vertex_id]], constant uint2 &cell [[buffer(0)]]) {\n"
    "  float x0 = -1.0 + 2.0 * float(cell.x) / 8.0, x1 = x0 + 0.25;\n"
    "  float y0 = 1.0 - 2.0 * float(cell.y) / 8.0, y1 = y0 - 0.25;\n"
    "  float2 p = float2((vid & 1) ? x1 : x0, (vid & 2) ? y1 : y0);\n"
    "  V o; o.pos = float4(p, 0.0, 1.0); return o; }\n"
    "fragment float4 sfs(V in [[stage_in]], constant uint2 &kf [[buffer(0)]]) {\n"
    "  uint k = kf.x, f = kf.y;\n"
    "  return float4(float((4u * k + f) & 255u), float(k), float(f & 255u), 255.0) / 255.0; }\n";

extern unsigned long long mach_absolute_time(void);
typedef struct { unsigned int numer, denom; } a8_timebase;
extern int mach_timebase_info(a8_timebase *info);

static int
stress_check(unsigned char *px, unsigned frame, unsigned draws, int say)
{
	int bad = 0;
	for (unsigned k = 0; k < 64; k++) {
		unsigned char *p = px + k * 4;
		unsigned w0 = 0, w1 = 0, w2 = 0, w3 = 0;
		if (k < draws) {
			w0 = (4 * k + frame) & 255;
			w1 = k;
			w2 = frame & 255;
			w3 = 255;
		}
		if (p[0] != w0 || p[1] != w1 || p[2] != w2 || p[3] != w3) {
			if (say && bad < 4)
				P("a8mtl:   frame %u pixel (%u,%u): %u %u %u %u, want %u %u %u %u\n", frame, k % 8,
				    k / 8, p[0], p[1], p[2], p[3], w0, w1, w2, w3);
			bad++;
		}
	}
	return bad;
}

static int
stress_test(id dev, unsigned frames, unsigned draws)
{
	id (*m0)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*m_c)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	id (*m_o)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
	id (*m_ooe)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id (*m_oe)(id, SEL, id, id *) = (id (*)(id, SEL, id, id *))objc_msgSend;
	id (*m_u_o)(id, SEL, NSUInteger) = (id (*)(id, SEL, NSUInteger))objc_msgSend;
	void (*m_u)(id, SEL, NSUInteger) = (void (*)(id, SEL, NSUInteger))objc_msgSend;
	id (*m_td)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char) =
	    (id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char))objc_msgSend;
	void (*m_cc)(id, SEL, MTLClearColor) = (void (*)(id, SEL, MTLClearColor))objc_msgSend;
	void (*m_draw)(id, SEL, NSUInteger, NSUInteger, NSUInteger) =
	    (void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))objc_msgSend;
	void (*m_bytes)(id, SEL, const void *, NSUInteger, NSUInteger) =
	    (void (*)(id, SEL, const void *, NSUInteger, NSUInteger))objc_msgSend;
	void (*m_get)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger) =
	    (void (*)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger))objc_msgSend;
	NSInteger (*m_i)(id, SEL) = (NSInteger (*)(id, SEL))objc_msgSend;

	if (draws > 64)
		draws = 64;
	id err = 0;
	id src = m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), stress_src);
	id lib = m_ooe(dev, S("newLibraryWithSource:options:error:"), src, 0, &err);
	if (!lib) {
		P("a8mtl: stress: newLibraryWithSource failed: %s\n", desc(err));
		return 3;
	}
	id vf = m_o(lib, S("newFunctionWithName:"), m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), "svs"));
	id ff = m_o(lib, S("newFunctionWithName:"), m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), "sfs"));
	if (!vf || !ff) {
		P("a8mtl: stress: functions missing\n");
		return 4;
	}
	id pd = m0(m0(objc_getClass("MTLRenderPipelineDescriptor"), S("alloc")), S("init"));
	m_o(pd, S("setVertexFunction:"), vf);
	m_o(pd, S("setFragmentFunction:"), ff);
	m_u(m_u_o(m0(pd, S("colorAttachments")), S("objectAtIndexedSubscript:"), 0), S("setPixelFormat:"), 70);
	err = 0;
	id ps = m_oe(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
	if (!ps) {
		P("a8mtl: stress: pipeline failed: %s\n", desc(err));
		return 5;
	}
	id tex[3];
	for (int i = 0; i < 3; i++) {
		id td = m_td(objc_getClass("MTLTextureDescriptor"),
		    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), 70, 8, 8, 0);
		m_u(td, S("setUsage:"), 5);
		m_u(td, S("setStorageMode:"), 0);
		tex[i] = m_o(dev, S("newTextureWithDescriptor:"), td);
	}
	id q = m0(dev, S("newCommandQueue"));
	a8_timebase tb = { 1, 1 };
	mach_timebase_info(&tb);
	MTLRegion r = { { 0, 0, 0 }, { 8, 8, 1 } };
	unsigned char px[8 * 8 * 4];
	int phase_bad[2] = { 0, 0 };
	unsigned long long phase_ns[2] = { 0, 0 };
	id inflight[3] = { 0, 0, 0 };
	unsigned inflight_frame[3] = { 0, 0, 0 };

	for (int phase = 0; phase < 2; phase++) {
		unsigned long long t0 = mach_absolute_time();
		for (unsigned f = 0; f < frames; f++) {
			void *pool = objc_autoreleasePoolPush();
			unsigned slot = phase ? f % 3 : 0;
			if (phase && inflight[slot]) {
				/* the slot comes round again: its frame must be complete and right */
				m0(inflight[slot], S("waitUntilCompleted"));
				m_get(tex[slot], S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, 32, r, 0);
				if (stress_check(px, inflight_frame[slot], draws, phase_bad[1] < 3))
					phase_bad[1]++;
				m0(inflight[slot], S("release"));
				inflight[slot] = 0;
			}
			id rpd = m0(objc_getClass("MTLRenderPassDescriptor"), S("renderPassDescriptor"));
			id rca = m_u_o(m0(rpd, S("colorAttachments")), S("objectAtIndexedSubscript:"), 0);
			m_o(rca, S("setTexture:"), tex[slot]);
			m_u(rca, S("setLoadAction:"), 2);
			m_u(rca, S("setStoreAction:"), 1);
			MTLClearColor cc = { 0, 0, 0, 0 };
			m_cc(rca, S("setClearColor:"), cc);
			id cb = m0(q, S("commandBuffer"));
			id enc = m_o(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
			if (!enc) {
				P("a8mtl: stress: no render encoder at frame %u\n", f);
				return 6;
			}
			m_o(enc, S("setRenderPipelineState:"), ps);
			for (unsigned k = 0; k < draws; k++) {
				unsigned cell[2] = { k % 8, k / 8 }, kf[2] = { k, f };
				m_bytes(enc, S("setVertexBytes:length:atIndex:"), cell, sizeof(cell), 0);
				m_bytes(enc, S("setFragmentBytes:length:atIndex:"), kf, sizeof(kf), 0);
				m_draw(enc, S("drawPrimitives:vertexStart:vertexCount:"), 4, 0, 4);  /* strip */
			}
			m0(enc, S("endEncoding"));
			m0(cb, S("commit"));
			if (!phase) {
				m0(cb, S("waitUntilCompleted"));
				if (m_i(cb, S("status")) != 4) {
					id e = m0(cb, S("error"));
					P("a8mtl: stress: frame %u status %ld %s\n", f, (long)m_i(cb, S("status")), desc(e));
					phase_bad[0]++;
				}
				m_get(tex[0], S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, 32, r, 0);
				if (stress_check(px, f, draws, phase_bad[0] < 3))
					phase_bad[0]++;
			} else {
				inflight[slot] = m0(cb, S("retain"));
				inflight_frame[slot] = f;
			}
			objc_autoreleasePoolPop(pool);
		}
		for (unsigned s = 0; phase && s < 3; s++) {
			if (!inflight[s])
				continue;
			m0(inflight[s], S("waitUntilCompleted"));
			m_get(tex[s], S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, 32, r, 0);
			if (stress_check(px, inflight_frame[s], draws, phase_bad[1] < 3))
				phase_bad[1]++;
			m0(inflight[s], S("release"));
			inflight[s] = 0;
		}
		phase_ns[phase] = (mach_absolute_time() - t0) * tb.numer / (tb.denom ? tb.denom : 1);
		P("a8mtl: stress phase %d (%s): %u frames x %u draws, %d frames wrong, %llu ms (%llu us/frame)\n",
		    phase + 1, phase ? "3 in flight" : "one at a time", frames, draws, phase_bad[phase],
		    phase_ns[phase] / 1000000ull, frames ? phase_ns[phase] / 1000ull / frames : 0ull);
	}
	int bad = phase_bad[0] + phase_bad[1];
	P("a8mtl: stress %s (%u frames x %u draws, twice)\n", bad ? "FAIL" : "PASS", frames, draws);
	return bad ? 1 : 0;
}

int
main(int argc, char **argv)
{
	id (*m0)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*m_c)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	id (*m_o)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
	id (*m_oe)(id, SEL, id, id *) = (id (*)(id, SEL, id, id *))objc_msgSend;
	id (*m_ooe)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	void (*m_fc)(id, SEL, const void *, NSUInteger, NSUInteger) =
	    (void (*)(id, SEL, const void *, NSUInteger, NSUInteger))objc_msgSend;
	id (*m_td)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char) =
	    (id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, signed char))objc_msgSend;
	void (*m_u)(id, SEL, NSUInteger) = (void (*)(id, SEL, NSUInteger))objc_msgSend;
	void (*m_rep)(id, SEL, MTLRegion, NSUInteger, const void *, NSUInteger) =
	    (void (*)(id, SEL, MTLRegion, NSUInteger, const void *, NSUInteger))objc_msgSend;
	void (*m_get)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger) =
	    (void (*)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger))objc_msgSend;
	void (*m_tex)(id, SEL, id, NSUInteger) = (void (*)(id, SEL, id, NSUInteger))objc_msgSend;
	void (*m_disp)(id, SEL, MTLSize, MTLSize) = (void (*)(id, SEL, MTLSize, MTLSize))objc_msgSend;
	NSInteger (*m_i)(id, SEL) = (NSInteger (*)(id, SEL))objc_msgSend;
	const char *(*m_s)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;

	const char *libpath = argc > 1 ? argv[1] : "/private/var/mobile/Library/a8air/AV1SW.metallib";
	unsigned bd = argc > 2 ? (unsigned)atoi(argv[2]) : 10u, nonuni = 0;
	unsigned shift = bd == 8 ? 0 : (16u - bd) & 31u;
	void *pool = objc_autoreleasePoolPush();
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", 2);
	id (*create)(void) = metal ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : 0;
	if (!create) {
		P("a8mtl: Metal.framework did not load\n");
		return 2;
	}
	id dev = create();
	P("a8mtl: MTLCreateSystemDefaultDevice -> %s\n", dev ? m_s(m0(dev, S("name")), S("UTF8String")) : "nil");
	if (!dev)
		return 2;
	if (argc > 1 && argv[1][0] == 'r' && argv[1][1] == 'e')        /* a8mtl render */
		return render_test(dev);
	if (argc > 1 && argv[1][0] == 's' && argv[1][1] == 't')        /* a8mtl stress [F] [D] */
		return stress_test(dev, argc > 2 ? (unsigned)atoi(argv[2]) : 60u,
		    argc > 3 ? (unsigned)atoi(argv[3]) : 64u);

	id err = 0;
	id path = m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), libpath);
	id url = m_o(objc_getClass("NSURL"), S("fileURLWithPath:"), path);
	id lib = m_oe(dev, S("newLibraryWithURL:error:"), url, &err);
	if (!lib) {
		P("a8mtl: newLibraryWithURL failed: %s\n", desc(err));
		return 3;
	}
	id fc = m0(m0(objc_getClass("MTLFunctionConstantValues"), S("alloc")), S("init"));
	m_fc(fc, S("setConstantValue:type:atIndex:"), &nonuni, MTLDataTypeUInt, 0);
	m_fc(fc, S("setConstantValue:type:atIndex:"), &bd, MTLDataTypeUInt, 1);
	id fname = m_c(objc_getClass("NSString"), S("stringWithUTF8String:"), "BlitLumaKernel_Uint");
	err = 0;
	id fn = m_ooe(lib, S("newFunctionWithName:constantValues:error:"), fname, fc, &err);
	if (!fn) {
		P("a8mtl: newFunctionWithName failed: %s\n", desc(err));
		return 4;
	}
	err = 0;
	id ps = m_oe(dev, S("newComputePipelineStateWithFunction:error:"), fn, &err);
	if (!ps) {
		P("a8mtl: compute pipeline failed: %s\n", desc(err));
		return 5;
	}
	P("a8mtl: pipeline made (kBitDepth %u, shift %u)\n", bd, shift);

	id td = m_td(objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTLPixelFormatR16Uint, 4, 4, 0);
	m_u(td, S("setUsage:"), 3);             /* ShaderRead | ShaderWrite */
	m_u(td, S("setStorageMode:"), 0);       /* Shared */
	id src = m_o(dev, S("newTextureWithDescriptor:"), td);
	id dst = m_o(dev, S("newTextureWithDescriptor:"), td);
	if (!src || !dst) {
		P("a8mtl: textures failed\n");
		return 6;
	}
	unsigned short in[16], out[16], fill[16];
	for (int i = 0; i < 16; i++) {
		in[i] = (unsigned short)(1100 + i);
		fill[i] = 0xaaaa;
		out[i] = 0;
	}
	MTLRegion r = { { 0, 0, 0 }, { 4, 4, 1 } };
	m_rep(src, S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), r, 0, in, 8);
	m_rep(dst, S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), r, 0, fill, 8);

	id q = m0(dev, S("newCommandQueue"));
	id cb = m0(q, S("commandBuffer"));
	id enc = m0(cb, S("computeCommandEncoder"));
	if (!q || !cb || !enc) {
		P("a8mtl: queue/command buffer/encoder missing (%p %p %p)\n", q, cb, enc);
		return 7;
	}
	m_o(enc, S("setComputePipelineState:"), ps);
	m_tex(enc, S("setTexture:atIndex:"), dst, 0);
	m_tex(enc, S("setTexture:atIndex:"), src, 1);
	MTLSize groups = { 1, 1, 1 }, threads = { 4, 4, 1 };
	m_disp(enc, S("dispatchThreadgroups:threadsPerThreadgroup:"), groups, threads);
	m0(enc, S("endEncoding"));
	m0(cb, S("commit"));
	m0(cb, S("waitUntilCompleted"));
	id cberr = m0(cb, S("error"));
	P("a8mtl: command buffer status %ld%s%s\n", (long)m_i(cb, S("status")), cberr ? ", error " : "",
	    cberr ? desc(cberr) : "");

	m_get(dst, S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), out, 8, r, 0);
	int bad = 0;
	for (int i = 0; i < 16; i++) {
		unsigned short want = (unsigned short)((unsigned)in[i] << shift);
		if (out[i] != want)
			bad++;
		P("a8mtl:   (%d,%d) src %u -> %u (want %u)%s\n", i % 4, i / 4, in[i], out[i], want,
		    out[i] == want ? "" : "  <-- differs");
	}
	P("a8mtl: %s (%d of 16 texels differ)\n", bad ? "FAIL" : "PASS", bad);
	objc_autoreleasePoolPop(pool);
	return bad ? 1 : 0;
}
