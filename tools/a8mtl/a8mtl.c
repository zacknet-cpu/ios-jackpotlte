/*
 * a8mtl: P13 phase 3 smoke test. Runs AV1SW's BlitLumaKernel_Uint through Metal.framework
 * (MTLCreateSystemDefaultDevice -> JackpotlteMetal, registered by libjackpotlte-fix v18i when
 * "a8mtl" is a line of /private/var/mobile/Library/a8metal/processes) and checks every output
 * texel: dst = (uint16)(src << shift), shift = kBitDepth == 8 ? 0 : 16 - kBitDepth.
 * Plain C over objc_msgSend (the PC's SDK copy has no framework headers), built like
 * userspace/jackpotlte-fix: clang + ld64.lld + small .tbd stubs (build.sh here).
 * Installed as /private/var/mobile/Library/a8air/a8mtl.app/a8mtl: the kernel inserts the fix
 * library only into programs with ".app/" in their path (kern_exec.c, a8fix=1).
 *   a8mtl [METALLIB] [BITDEPTH]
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
