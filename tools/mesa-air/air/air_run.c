/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * air_run: draw with a Metal shader and read the pixels back.
 *
 * This is the half of M1 that compiling cannot give. The shader comes out of a
 * .metallib, through air_to_nir, into a Gallium pipe_shader_state as
 * PIPE_SHADER_IR_NIR -- which both drivers of interest accept natively: ir3
 * is a NIR compiler, and softpipe takes NIR through nir_to_tgsi. One quad is
 * drawn into a 32-bit-float render target and one pixel is printed, so the
 * result is a number and not a picture.
 *
 * On this machine the screen is softpipe, so the whole path can be run with no
 * GPU at all. On the phone the same source wants the freedreno screen that
 * tools/mesa/freedreno-darwin.patch already creates inside the port's Mesa
 * (osmesa_create_gpu_screen), and nothing else about it changes.
 *
 * usage: air_run FILE[.metallib] [FUNCTION]
 */

#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_module.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_shader_tokens.h"
#include "pipe/p_state.h"
#include "target-helpers/inline_sw_helper.h"
#include "null/null_sw_winsys.h"
#if defined(GALLIUM_FREEDRENO) || defined(GALLIUM_PANFROST)
#ifdef GALLIUM_FREEDRENO
#include "freedreno/drm/freedreno_drm_public.h"
#else
#include "panfrost/drm/panfrost_drm_public.h"
#endif
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include <xf86drm.h>
#endif
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/u_debug.h"
#include "util/u_memory.h"

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <signal.h>
/* <sys/ucontext.h>, not <ucontext.h>: the latter refuses to be included
 * without _XOPEN_SOURCE on the iOS SDK, and userland/src/inject.c takes the
 * same route for the same reason.
 */
#include <sys/ucontext.h>
#endif

#define WIDTH 4
#define HEIGHT 4

/* The texture bound for every sampled texture the shader declares: four by
 * four, 32-bit floats, each texel a number that says which texel it is. The
 * sampler is nearest with no mip filter and clamped addressing, and the
 * coordinate the vertex shader hands over is the centre of texel (1, 1), so
 * a correct sample is an exact equality and not a tolerance -- no filtering
 * weights, no wrap arithmetic, nothing to round.
 *
 * This verifies the texture operations whose sampler the API chooses (nine
 * modules of the corpus) and those that take no sampler at all (twenty-nine,
 * which fetch by integer coordinate). It cannot verify the two whose sampler
 * the shader declares itself: that needs Metal's 64-bit sampler word decoded,
 * which it is not.
 */
#define TEX_SIZE 4
#define TEX_X 1
#define TEX_Y 1

/* Slot is in the value on purpose. Binding one texture to every slot makes a
 * shader that reads the wrong slot return the right texel, which is a test
 * passing for the wrong reason -- the third time that shape of mistake has
 * turned up here, after the 2D texture bound for a 3D sampler and the colour
 * attachment nothing stored to. Looked for deliberately this time rather than
 * tripped over: slot n adds a thousand times n, so a misbinding is visible.
 */
static void
texel_value(unsigned slot, unsigned x, unsigned y, unsigned z, float out[4])
{
   /* 11-29: AIR_RUN_TEXFILL=unit -- the same distinguishable pattern scaled into
    * [0, 1] ((x+1)/8 + slot/16, ...), for shaders whose control flow reads a
    * texture as a 0..1 map (ARKitCore blur_cubemap: the loop count follows its
    * 'roughness' texture, and 100+ made every run exceed the job limit) */
   static int unit = -1;
   if (unit < 0) {
      const char *e = getenv("AIR_RUN_TEXFILL");
      unit = e && !strcmp(e, "unit");
   }
   if (unit) {
      out[0] = (x + 1) / 8.0f + slot / 16.0f;
      out[1] = (y + 1) / 8.0f;
      out[2] = (x + y + z + 1) / 16.0f;
      out[3] = 1.0f;
      return;
   }
   out[0] = 100.0f + x + 1000.0f * slot;
   out[1] = 200.0f + y;
   out[2] = 300.0f + x + y + z;
   out[3] = 400.0f;
}

#ifdef __APPLE__
/*
 * A program that dies on this port leaves nothing behind: the kernel says
 * "Failed to send exception EXC_CORPSE_NOTIFY" and that is the end of it. So
 * print the fault before dying. These two functions are userland/src/inject.c's
 * say_the_fault()/watch_for_faults() (branch sileo2, 6683521), with the slide
 * taken from this program's own image rather than from the shared cache, since
 * the pc of interest is in air_run or in libOSMesa and not in iOS.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
   ucontext_t *context = context_in;
   uintptr_t slide = (uintptr_t)_dyld_get_image_vmaddr_slide(0);
   uintptr_t pc = 0, lr = 0, fp = 0;

   if (context != NULL && context->uc_mcontext != NULL) {
      pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
      lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
      fp = (uintptr_t)context->uc_mcontext->__ss.__fp;
   }
   /* who called, by the frame pointers: on arm64 each frame holds the previous
    * at [fp] and its return address at [fp + 8]
    */
   char frames[8 * 20 + 1] = "";
   size_t used = 0;
   for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
      uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
      if (ret == 0)
         break;
      used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
      fp = next > fp ? next : 0;   /* the chain only ever goes up the stack */
   }
   fprintf(stderr, "air_run: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n",
           signal_number, info != NULL ? info->si_addr : NULL, pc - slide, lr - slide,
           frames);
   fflush(stderr);
   signal(signal_number, SIG_DFL);
   raise(signal_number);
}

static void
watch_for_faults(void)
{
   struct sigaction action;

   memset(&action, 0, sizeof(action));
   action.sa_sigaction = say_the_fault;
   action.sa_flags = SA_SIGINFO | SA_RESETHAND;
   sigaction(SIGSEGV, &action, NULL);
   sigaction(SIGBUS, &action, NULL);
}
#else
static void watch_for_faults(void) {}
#endif

/* set by --library: the fill below is then floats, for the reason given there */
static bool library_fill = false;

/* set by --zero: every buffer the shader reads is zeroed instead of patterned.
 *
 * For the 14 kernels whose loops leave on a count or a sentinel read out of a
 * buffer, the pattern is not an input at all -- the loop never ends and the GPU
 * runs forever (docs/dev/air.md section 5, tools/air/kstruct.py). Zeros are a
 * degenerate input but a *defined* one: a count of zero means the loop runs no
 * times, so the kernel reaches its end and the hardware answers. What that
 * proves is that the translated shader runs on the Adreno without hanging; it
 * proves nothing about what the kernel computes, and the harness says so rather
 * than printing the zeros as a result.
 */
static bool zero_fill = false;

/* set by --ones: every byte is 0xff.
 *
 * The other half of the same idea. A loop that counts up to a value from a
 * buffer ends at once when that value is zero; a loop that walks until it meets
 * a sentinel -- MetalFaceMask's span tables leave on -1 -- never meets it in a
 * buffer of zeros, and ends at once in a buffer of 0xff. Neither fill is an
 * input the kernel was written for, and between them they let most of these
 * kernels reach their end instead of running forever. Which of the two a kernel
 * terminates under is itself a fact about its shape.
 */
static bool ones_fill = false;

/* The argument buffer of a wrapped library function holds floats, not the byte
 * pattern.
 *
 * Every one of these functions is compiled with no-nans-fp-math and
 * no-infs-fp-math: the module promises its inputs are finite. Arbitrary bytes
 * are mostly not -- they are infinities, NaNs and denormals -- so the inputs
 * would land outside the contract the shader was compiled under, where
 * 0 * inf may legally be either NaN or inf and a disagreement means nothing.
 * One case did disagree exactly there (folded NaN, softpipe +inf) and said
 * nothing about either side.
 *
 * Word w is ((w * 13) % 29 - 14) / 4: finite, exactly representable in
 * binary32, and different for 29 words running -- so a harness that mixed up
 * two slots, or two lanes of one slot, would get a different answer. cpuref.py
 * fills the same words.
 */
static uint8_t
library_byte(unsigned i)
{
   float f = (float)((int)((i / 4 * 13) % 29) - 14) / 4.0f;
   uint32_t u;
   memcpy(&u, &f, sizeof(u));
   return (u >> (8 * (i % 4))) & 0xff;
}

/* the pattern cpuref.py and air2nir --eval fill their buffers with, so that
 * all three agree on what the shader was given
 */
static uint8_t
pattern_byte(unsigned i)
{
   if (zero_fill)
      return 0;
   if (ones_fill)
      return 0xff;
   return library_fill ? library_byte(i) : (i * 7 + 13) & 0xff;
}

/* --buffer N@OFF=HEX puts those bytes into buffer N at that offset, over
 * whatever fill the rest of it keeps.
 *
 * It exists because the kernels that never finish do not need a whole buffer
 * chosen for them: they need a span table in one slot and a row index in
 * another, and the value their exit test compares against is a field or two
 * (tools/air/kinput.py works out which, and prints these arguments). A file is
 * one fill for every buffer, so it cannot say "this slot and not that one".
 * Offsets are decimal so that a job line stays readable; init.c splits a line
 * on blanks and knows no variables, so each kernel has to be one line.
 */
struct buffer_patch {
   unsigned index;
   unsigned off;
   unsigned len;
   uint8_t *bytes;
};
static struct buffer_patch patches[64];
static unsigned num_patches;

/* Parses "N@OFF=HEX". Returns false when the argument is not that shape, so
 * that --buffer keeps meaning a file name and a typo is not read as one.
 */
static bool
add_buffer_patch(const char *spec)
{
   char *end;
   unsigned long index = strtoul(spec, &end, 10);
   if (end == spec || *end != '@')
      return false;
   const char *p = end + 1;
   unsigned long off = strtoul(p, &end, 10);
   if (end == p || *end != '=')
      return false;

   const char *hex = end + 1;
   size_t n = strlen(hex);
   if (!n || n % 2)
      return false;
   for (size_t i = 0; i < n; i++)
      if (!isxdigit((unsigned char)hex[i]))
         return false;

   if (num_patches == ARRAY_SIZE(patches)) {
      fprintf(stderr, "air_run: more than %zu --buffer patches\n", ARRAY_SIZE(patches));
      exit(2);
   }
   struct buffer_patch *q = &patches[num_patches++];
   q->index = index;
   q->off = off;
   q->len = n / 2;
   q->bytes = malloc(q->len);
   for (unsigned i = 0; i < q->len; i++) {
      char byte[3] = { hex[2 * i], hex[2 * i + 1], 0 };
      q->bytes[i] = strtoul(byte, NULL, 16);
   }
   return true;
}

/* Writes the patches for one buffer and returns how many bytes they wrote.
 *
 * A patch that does not fit is refused out loud rather than clipped: these
 * bytes are what makes a loop end, and a kernel that silently did not get its
 * sentinel hangs the GPU, which the next boot pays for.
 */
static unsigned
apply_buffer_patches(unsigned index, uint8_t *bits, unsigned bytes)
{
   unsigned written = 0;
   for (unsigned i = 0; i < num_patches; i++) {
      const struct buffer_patch *q = &patches[i];
      if (q->index != index)
         continue;
      if (q->off + q->len > bytes) {
         printf("air_run: --buffer %u@%u= is %u bytes past the end of this %u-byte "
                "buffer and was NOT written\n", q->index, q->off,
                q->off + q->len - bytes, bytes);
         continue;
      }
      memcpy(bits + q->off, q->bytes, q->len);
      written += q->len;
   }
   return written;
}

/* Fill a buffer the shader is about to read.
 *
 * AIR_RUN_BUFFER=FILE puts that file's bytes there instead of the pattern,
 * which is what lets a test choose the arguments an operation is called on.
 * The reason it has to be a buffer and not a constant in the shader: ir3
 * folds, so a shader that computes air.fast_round(0.5) from an immediate is
 * answered by the compiler and the Adreno never runs the instruction -- the
 * test would pass without the hardware having been asked. A value loaded from
 * a buffer cannot be folded, and the harness knows what it put there.
 *
 * Returns how many bytes came from the file, so the caller can say so rather
 * than claim a fill it did not do. A file shorter than the buffer leaves the
 * rest as the pattern.
 */
static unsigned
fill_buffer(unsigned index, uint8_t *bits, unsigned bytes)
{
   for (unsigned k = 0; k < bytes; k++)
      bits[k] = pattern_byte(k);

   unsigned patched = apply_buffer_patches(index, bits, bytes);
   if (patched)
      printf("air_run: buffer at index %u, %u of its %u bytes from --buffer %u@...\n",
             index, patched, bytes, index);

   const char *path = getenv("AIR_RUN_BUFFER");
   if (!path || !*path)
      return 0;

   FILE *f = fopen(path, "rb");
   if (!f) {
      fprintf(stderr, "air_run: AIR_RUN_BUFFER=%s: %s\n", path, strerror(errno));
      return 0;
   }
   size_t got = fread(bits, 1, bytes, f);
   fclose(f);
   /* the file is the coarser statement -- one fill for every buffer -- so the
    * per-slot patches go on top of it and not under it
    */
   apply_buffer_patches(index, bits, bytes);
   return got;
}

/* A vertex shader for the quad: it takes the position as attribute 0 and
 * passes it through. Written here rather than translated, because what is
 * under test is the fragment shader; when the .metallib has a vertex shader of
 * its own that is a separate run.
 */
static nir_shader *
quad_vertex_shader(const nir_shader_compiler_options *options, unsigned num_varyings,
                   nir_shader *fs)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "quad");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in,
                                          glsl_vec4_type(), "pos_in");
   in->data.location = VERT_ATTRIB_GENERIC0;
   in->data.driver_location = 0;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                           glsl_vec4_type(), "pos_out");
   out->data.location = VARYING_SLOT_POS;
   out->data.driver_location = 0;
   nir_store_var(&b, out, nir_load_var(&b, in), 0xf);

   /* One constant coordinate per varying the fragment shader reads: the
    * centre of texel (TEX_X, TEX_Y), so every fragment samples the same
    * texel and the expected value is a single known one.
    */
   float c = (TEX_X + 0.5f) / TEX_SIZE;
   float d = (TEX_Y + 0.5f) / TEX_SIZE;
   /* AIR_RUN_TEXCOORD=U,V: another constant coordinate (11-29: QuartzCore's asg/blur fragments
    * sample at +-0.5 texel from the centre of texel (1,1), exactly on texel edges, where a
    * nearest sample may round either way on two implementations) */
   {
      const char *e = getenv("AIR_RUN_TEXCOORD");
      float u, v;
      if (e && sscanf(e, "%f,%f", &u, &v) == 2) {
         c = u;
         d = v;
      }
   }
   /* 11-29: each output now has the fragment input's own location, type (component count,
    * float / half / integer) and interpolation. Writing every varying as a vec4 at VAR0 + i
    * was invisible to softpipe but not to panfrost, which lays varyings out by type: QuartzCore's
    * path_stroke fragments read four 1-component varyings and got zeros on the Mali. */
   unsigned n = 0;
   if (fs) {
      nir_foreach_shader_in_variable(fv, fs) {
         if (fv->data.location < VARYING_SLOT_VAR0)
            continue;
         const struct glsl_type *t = glsl_without_array(fv->type);
         unsigned comps = glsl_get_vector_elements(t);
         enum glsl_base_type bt = glsl_get_base_type(t);
         if (comps < 1 || comps > 4 || glsl_type_is_array(fv->type))
            continue;
         nir_variable *v = nir_variable_create(b.shader, nir_var_shader_out, fv->type, "varying");
         v->data.location = fv->data.location;
         v->data.location_frac = fv->data.location_frac;
         v->data.driver_location = 1 + n++;
         v->data.interpolation = fv->data.interpolation;
         nir_def *val;
         if (bt == GLSL_TYPE_INT || bt == GLSL_TYPE_UINT)
            val = nir_imm_ivec4(&b, TEX_X, TEX_Y, TEX_X, 1);
         else if (bt == GLSL_TYPE_INT16 || bt == GLSL_TYPE_UINT16)
            val = nir_u2u16(&b, nir_imm_ivec4(&b, TEX_X, TEX_Y, TEX_X, 1));
         else if (bt == GLSL_TYPE_FLOAT16)
            val = nir_f2f16(&b, nir_imm_vec4(&b, c, d, c, 1.0f));
         else
            val = nir_imm_vec4(&b, c, d, c, 1.0f);
         nir_store_var(&b, v, nir_trim_vector(&b, val, comps), (1u << comps) - 1);
      }
   } else {
      for (unsigned i = 0; i < num_varyings; i++) {
         nir_variable *v = nir_variable_create(b.shader, nir_var_shader_out,
                                               glsl_vec4_type(), "varying");
         v->data.location = VARYING_SLOT_VAR0 + i;
         v->data.driver_location = 1 + i;
         v->data.interpolation = INTERP_MODE_SMOOTH;
         nir_store_var(&b, v, nir_imm_vec4(&b, c, d, c, 1.0f), 0xf);
      }
      n = num_varyings;
   }
   b.shader->num_inputs = 1;
   b.shader->num_outputs = 1 + n;
   return b.shader;
}

/* What a Gallium driver expects of a shader it is handed: NIR's own system
 * values lowered to the hardware's, and I/O as intrinsics rather than
 * variables. The same three passes are in tools/mesa/air-ir3.patch; when a
 * fourth place needs them they should become one function of the frontend.
 */
static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* AIR_RUN_CHECK_UPLOAD=1: read a texture or image straight back after it was filled, before
 * any GPU work, and print texels (0,0) and (1,1). Test 2 (BlitLumaKernel_Uint) came back all
 * zeros on the Mali-G71 with a correct-looking shader and descriptors (11-29 trace, also with
 * PAN_MESA_DEBUG=linear): this says whether the fill ever reached the buffer the GPU reads. */
/* 11-29: one test texture or image of any shape the corpus binds in a kernel: 1D,
 * 1D/2D array (TEX_SIZE layers), 3D (TEX_SIZE deep), cube (6 faces) and cube array
 * (2 cubes, 12 layer-faces). Layer/face/slice z is filled by the same rule as a 3D
 * slice, texel (x, y, z) of slot n = (100+x+1000n, 200+y, 300+x+y+z, 400). NULL with
 * a message for a shape it does not make (multisample, buffer, rect). */
static struct pipe_resource *
make_test_texture(struct pipe_screen *screen, struct pipe_context *pipe, const char *name,
                  const char *what, unsigned slot, enum glsl_sampler_dim dim, bool arr,
                  enum pipe_format fmt, bool isf, unsigned bind, unsigned *layers_out)
{
   enum pipe_texture_target target;
   unsigned height = TEX_SIZE, depth0 = 1, layers = 1;
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:
      target = arr ? PIPE_TEXTURE_1D_ARRAY : PIPE_TEXTURE_1D;
      height = 1;
      layers = arr ? TEX_SIZE : 1;
      break;
   case GLSL_SAMPLER_DIM_2D:
      target = arr ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D;
      layers = arr ? TEX_SIZE : 1;
      break;
   case GLSL_SAMPLER_DIM_3D:
      if (arr)
         goto refuse;
      target = PIPE_TEXTURE_3D;
      depth0 = layers = TEX_SIZE;
      break;
   case GLSL_SAMPLER_DIM_CUBE:
      target = arr ? PIPE_TEXTURE_CUBE_ARRAY : PIPE_TEXTURE_CUBE;
      layers = arr ? 12 : 6;
      break;
   default:
   refuse:
      fprintf(stderr, "air_run: %s uses %s of a kind this harness does not bind (dim %u%s at %u)\n",
              name, what, dim, arr ? ", array" : "", slot);
      return NULL;
   }
   struct pipe_resource templ = {
      .target = target, .format = fmt,
      .width0 = TEX_SIZE, .height0 = height, .depth0 = depth0,
      .array_size = target == PIPE_TEXTURE_3D ? 1 : layers,
      .bind = bind,
   };
   struct pipe_resource *res = screen->resource_create(screen, &templ);
   if (!res) {
      fprintf(stderr, "air_run: the driver would not make %s %u (%s)\n", what, slot,
              util_format_short_name(fmt));
      return NULL;
   }
   static float texels[TEX_SIZE * TEX_SIZE * 12 * 4];
   static int32_t itexels[TEX_SIZE * TEX_SIZE * 12 * 4];
   for (unsigned z = 0; z < layers; z++)
      for (unsigned y = 0; y < height; y++)
         for (unsigned x = 0; x < TEX_SIZE; x++) {
            unsigned k = ((z * height + y) * TEX_SIZE + x) * 4;
            texel_value(slot, x, y, z, &texels[k]);
            for (unsigned c = 0; c < 4; c++)
               itexels[k + c] = (int32_t)texels[k + c];
         }
   struct pipe_box box = { .width = TEX_SIZE, .height = height, .depth = layers };
   pipe->texture_subdata(pipe, res, 0, PIPE_MAP_WRITE, &box,
                         isf ? (const void *)texels : (const void *)itexels,
                         TEX_SIZE * 4 * sizeof(float), height * TEX_SIZE * 4 * sizeof(float));
   *layers_out = layers;
   return res;
}

static void
check_upload(struct pipe_context *pipe, struct pipe_resource *res, unsigned depth,
             bool is_float, const char *what, unsigned i)
{
   const char *e = getenv("AIR_RUN_CHECK_UPLOAD");
   if (!e || !*e || *e == '0')
      return;
   struct pipe_transfer *xfer;
   void *pix = pipe->texture_map(pipe, res, 0, PIPE_MAP_READ,
                                 &(struct pipe_box){ .width = TEX_SIZE, .height = TEX_SIZE,
                                                     .depth = depth }, &xfer);
   if (!pix) {
      printf("air_run: upload check: %s %u could not be mapped\n", what, i);
      return;
   }
   printf("air_run: upload check: %s %u right after the fill (stride %u), texels (0,0) and (1,1):",
          what, i, (unsigned)xfer->stride);
   for (unsigned t = 0; t < 2; t++)
      for (unsigned c = 0; c < 4; c++) {
         unsigned k = (t * (xfer->stride / (4 * sizeof(float))) + t) * 4 + c;
         if (is_float)
            printf(" %g", (double)((float *)pix)[k]);
         else
            printf(" %d", ((int32_t *)pix)[k]);
      }
   printf("\n");
   pipe->texture_unmap(pipe, xfer);
}

/* AIR_RUN_BUFSIZE=N: bytes for a buffer whose size the shader does not declare (default 65536;
 * 11-29: QuartzCore's APL kernels write their unsized 'destination' past 4 KB and the Mali took
 * an MMU fault on the next page -- a harness input, not a GPU fault). */
static unsigned
unsized_buffer_bytes(void)
{
   const char *e = getenv("AIR_RUN_BUFSIZE");
   unsigned v = e ? (unsigned)strtoul(e, NULL, 0) : 0;
   return v >= 16 && v <= (64u << 20) ? v : 65536u;
}

/* --selftest subgroup | shuffle (11-29): a compute shader built here with nir_builder, 16 threads
 * (4x4), each writing eight words, to see what the subgroup primitives return on this GPU:
 * the Mali-G71 cannot execute WMASK (Mesa 0114 builds the ballot from CLPER_OLD on v6), and the
 * shuffle loops of compute_apl_fast and VideoProcessing's kernels then ran past the job timeout.
 *   subgroup: [0] lane  [1] ballot(true)  [2] read_invocation(idx, 0)  [3] read_invocation(idx, 1)
 *             [4] elect  [5] ballot(idx odd)  [6] subgroup_size  [7] idx
 *   shuffle:  [0] lane  [1] shuffle(idx, (lane + 1) & 3)  [2] shuffle(idx, 0)  [3..7] idx */
static const char *selftest;
static const char *links[8];

static unsigned num_links;
static bool finish_or_say_why(struct pipe_screen *screen, struct pipe_context *pipe,
                              const char *what);

static nir_shader *quad_vertex_shader(const nir_shader_compiler_options *options,
                                      unsigned num_varyings, nir_shader *fs);
static void finalize_for_gallium(nir_shader *nir, struct pipe_screen *screen);

/* --selftest frag: the same primitives in a FRAGMENT shader over a 4x4 r32g32b32a32_uint target
 * (the G71's CLPER_OLD returned 0 in every compute test; Mesa only uses it for fragment
 * derivatives). Per pixel: R lane, G ballot(true), B read_invocation(px, 0), A read_invocation(px, 1),
 * px = x + 4 y from the fragment position. */
static int
run_selftest_frag(struct pipe_screen *screen)
{
   const nir_shader_compiler_options *fopts =
      screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_FRAGMENT);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, fopts, "air_run_selftest_fs");
   /* 11-29: AIR_RUN_ST_FMT=u32 (default) | f32 | rgba8 and AIR_RUN_ST_PRIM=strip (default) |
    * tri: the selftest's target format and primitive, to find why the Mali writes only pixel
    * (0,0) of this draw while a8mtl's (RGBA8, one big triangle, no vertex buffer) covers 16.
    * rgba8 writes the float results / 4 (fragcoord 0.5 -> 0.125 -> 32). */
   const char *stf = getenv("AIR_RUN_ST_FMT"), *stp = getenv("AIR_RUN_ST_PRIM");
   int st_fmt = stf && !strcmp(stf, "f32") ? 1 : stf && !strcmp(stf, "rgba8") ? 2 : 0;
   bool st_tri = stp && !strcmp(stp, "tri");
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                           st_fmt ? glsl_vec4_type() : glsl_uvec4_type(), "c");
   out->data.location = FRAG_RESULT_DATA0;
   nir_def *v;
   int deriv_mode = 0;
   bool deriv = !strcmp(selftest, "deriv");
   bool fcoord = !strcmp(selftest, "fragcoord");
   if (fcoord) {
      /* 11-29 --selftest fragcoord: no cross-lane op, only the pixel's own position, to tell
       * whether the selftest draw covers all 16 pixels on the Mali (frag and deriv wrote only
       * pixel 0 there). Expect (x+0.5, y+0.5, z, w) per pixel. */
      nir_variable *fcv = nir_variable_create(b.shader, nir_var_system_value,
                                              glsl_vec4_type(), "frag_coord");
      fcv->data.location = SYSTEM_VALUE_FRAG_COORD;
      v = nir_load_var(&b, fcv);
      deriv = true; /* print as floats */
   } else if (deriv) {
      /* 11-29 --selftest deriv: fragment derivatives, which Bifrost v6 builds from the
       * same CLPER_OLD the compute selftests saw return 0. The corpus batches cannot see
       * this: their varyings are constant over the quad, so a derivative of 0 is right
       * there. Per pixel, as float bits: ddx_fine(x), ddy_fine(y) (both 1 everywhere),
       * ddx_fine(x*x), ddy_coarse(y*y) (2x+1 and the coarse value of the quad's row 0). */
      /* as a system-value VARIABLE, which finalize_for_gallium turns into the
       * input softpipe needs (its load_frag_coord intrinsic reads zeros) */
      nir_variable *fcv = nir_variable_create(b.shader, nir_var_system_value,
                                              glsl_vec4_type(), "frag_coord");
      fcv->data.location = SYSTEM_VALUE_FRAG_COORD;
      nir_def *fc = nir_load_var(&b, fcv);
      nir_def *fx = nir_channel(&b, fc, 0), *fy = nir_channel(&b, fc, 1);
      /* 11-30 AIR_RUN_ST_DERIV=2|3|4 (Mesa 0122, the G71's DSTEP derivatives): 2 = axes,
       * ddx(x) ddy(x) ddx(y) ddy(y); 3 = fine/coarse, ddx_fine(x*y) ddy_fine(x*y)
       * ddx_coarse(x*y) ddy_coarse(x*y); 4 = 16-bit, ddx(x) ddy(y) ddx(x*x) ddy(x*y) in f16 */
      const char *dvm = getenv("AIR_RUN_ST_DERIV");
      deriv_mode = dvm ? atoi(dvm) : 1;
      nir_def *xy = nir_fmul(&b, fx, fy);
      if (deriv_mode == 2) {
         v = nir_vec4(&b, nir_ddx(&b, fx), nir_ddy(&b, fx), nir_ddx(&b, fy), nir_ddy(&b, fy));
      } else if (deriv_mode == 3) {
         v = nir_vec4(&b, nir_ddx_fine(&b, xy), nir_ddy_fine(&b, xy), nir_ddx_coarse(&b, xy),
                      nir_ddy_coarse(&b, xy));
      } else if (deriv_mode == 4) {
         nir_def *hx = nir_f2f16(&b, fx), *hy = nir_f2f16(&b, fy);
         v = nir_f2f32(&b, nir_vec4(&b, nir_ddx(&b, hx), nir_ddy(&b, hy),
                                    nir_ddx(&b, nir_fmul(&b, hx, hx)),
                                    nir_ddy(&b, nir_fmul(&b, hx, hy))));
      } else {
         deriv_mode = 1;
         v = nir_vec4(&b, nir_ddx_fine(&b, fx), nir_ddy_fine(&b, fy),
                      nir_ddx_fine(&b, nir_fmul(&b, fx, fx)), nir_ddy_coarse(&b, nir_fmul(&b, fy, fy)));
      }
   } else {
      nir_def *pos = nir_f2u32(&b, nir_load_frag_coord(&b));
      nir_def *px = nir_iadd(&b, nir_channel(&b, pos, 0), nir_imul_imm(&b, nir_channel(&b, pos, 1), 4));
      nir_def *lane = nir_load_subgroup_invocation(&b);
      v = nir_vec4(&b, lane, nir_ballot(&b, 1, 32, nir_imm_true(&b)),
                   nir_read_invocation(&b, px, nir_imm_int(&b, 0)),
                   nir_read_invocation(&b, px, nir_imm_int(&b, 1)));
   }
   if (st_fmt == 2)
      v = nir_fmul_imm(&b, v, 0.25);
   nir_store_var(&b, out, v, 0xf);
   b.shader->num_outputs = 1;
   nir_shader *fs = b.shader;
   finalize_for_gallium(fs, screen);

   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = st_fmt == 1 ? PIPE_FORMAT_R32G32B32A32_FLOAT :
                st_fmt == 2 ? PIPE_FORMAT_R8G8B8A8_UNORM : PIPE_FORMAT_R32G32B32A32_UINT,
      .width0 = 4, .height0 = 4, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_resource *rt = screen->resource_create(screen, &templ);
   /* 11-29: samples = 1 as libredwoodair sets it (AIR_RUN_FB_SAMPLES0=1: the old 0) */
   struct pipe_framebuffer_state fb = { .width = 4, .height = 4, .nr_cbufs = 1,
                                        .samples = getenv("AIR_RUN_FB_SAMPLES0") ? 0 : 1 };
   fb.cbufs[0] = pipe->create_surface(pipe, rt, &(struct pipe_surface){ .format = templ.format });
   pipe->set_framebuffer_state(pipe, &fb);
   pipe->set_viewport_states(pipe, 0, 1, &(struct pipe_viewport_state){
      .scale = { 2.0f, -2.0f, 1.0f }, .translate = { 2.0f, 2.0f, 0.0f } });
   pipe->bind_blend_state(pipe, pipe->create_blend_state(pipe, &(struct pipe_blend_state){
      .rt[0].colormask = PIPE_MASK_RGBA }));
   pipe->set_blend_color(pipe, &(struct pipe_blend_color){ 0 });
   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){ 0 });
   pipe->bind_depth_stencil_alpha_state(pipe, pipe->create_depth_stencil_alpha_state(pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 }));
   /* 11-29: scissor on, box = the target, as libredwoodair draws (air_metal.c): without it the
    * Mali wrote only pixel (0,0) of this 4x4 draw (--selftest fragcoord), while a8mtl's Metal
    * path, which sets one, covers all 16 */
   pipe->bind_rasterizer_state(pipe, pipe->create_rasterizer_state(pipe, &(struct pipe_rasterizer_state){
      .cull_face = PIPE_FACE_NONE, .scissor = 1, .half_pixel_center = 1, .bottom_edge_rule = 1,
      .depth_clip_near = 1, .depth_clip_far = 1 }));
   pipe->set_scissor_states(pipe, 0, 1, &(struct pipe_scissor_state){ 0, 0, 4, 4 });
   static const float strip[] = { -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1 };
   static const float tri[] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1, 0, 0, 0, 1 };
   const float *verts = st_tri ? tri : strip;
   struct pipe_resource *vbuf = pipe_buffer_create(screen, PIPE_BIND_VERTEX_BUFFER,
                                                   PIPE_USAGE_DEFAULT, sizeof(strip));
   pipe_buffer_write(pipe, vbuf, 0, sizeof(strip), verts);
   pipe->set_vertex_buffers(pipe, 1, &(struct pipe_vertex_buffer){ .buffer.resource = vbuf });
   pipe->bind_vertex_elements_state(pipe, pipe->create_vertex_elements_state(pipe, 1,
      &(struct pipe_vertex_element){ .src_offset = 0, .src_stride = 16, .vertex_buffer_index = 0,
                                     .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT }));
   const nir_shader_compiler_options *vopts =
      screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_VERTEX);
   nir_shader *vs = quad_vertex_shader(vopts, 0, NULL);
   finalize_for_gallium(vs, screen);
   pipe->bind_vs_state(pipe, pipe->create_vs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = vs }));
   pipe->bind_fs_state(pipe, pipe->create_fs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = fs }));
   union pipe_color_union clear = { .ui = { 0xaaaaaaaau, 0xaaaaaaaau, 0xaaaaaaaau, 0xaaaaaaaau } };
   pipe->clear(pipe, PIPE_CLEAR_COLOR, NULL, &clear, 0.0, 0);
   pipe->draw_vbo(pipe, &(struct pipe_draw_info){ .mode = st_tri ? MESA_PRIM_TRIANGLES
                                                                 : MESA_PRIM_TRIANGLE_STRIP,
                                                  .index_bounds_valid = true, .max_index = 3,
                                                  .instance_count = 1 },
                  0, NULL, &(struct pipe_draw_start_count_bias){ .start = 0,
                                                                 .count = st_tri ? 3 : 4 }, 1);
   finish_or_say_why(screen, pipe, "selftest frag");
   struct pipe_transfer *xfer;
   uint32_t *p = pipe->texture_map(pipe, rt, 0, PIPE_MAP_READ,
                                   &(struct pipe_box){ .width = 4, .height = 4, .depth = 1 }, &xfer);
   if (!p) {
      fprintf(stderr, "air_run: selftest frag: no read-back\n");
      return 1;
   }
   if (fcoord)
      printf("air_run: selftest fragcoord on %s, per pixel: x y z w\n", screen->get_name(screen));
   else if (deriv)
      printf("air_run: selftest deriv%s on %s, per pixel: %s\n",
             deriv_mode == 2 ? "2" : deriv_mode == 3 ? "3" : deriv_mode == 4 ? "4" : "",
             screen->get_name(screen),
             deriv_mode == 2 ? "ddx(x) ddy(x) ddx(y) ddy(y)" :
             deriv_mode == 3 ? "ddx_fine(x*y) ddy_fine(x*y) ddx_coarse(x*y) ddy_coarse(x*y)" :
             deriv_mode == 4 ? "f16: ddx(x) ddy(y) ddx(x*x) ddy(x*y)" :
             "ddx_fine(x) ddy_fine(y) ddx_fine(x*x) ddy_coarse(y*y)");
   else
      printf("air_run: selftest frag on %s, per pixel: lane ballot(true) read_inv(px,0) read_inv(px,1)\n",
             screen->get_name(screen));
   for (unsigned y = 0; y < 4; y++)
      for (unsigned x = 0; x < 4; x++) {
         if (st_fmt == 2) {
            const uint8_t *q8 = (const uint8_t *)p + y * xfer->stride + x * 4;
            printf("  px%02u (%u,%u): %3u %3u %3u %3u (rgba8, value/4)\n", x + 4 * y, x, y,
                   q8[0], q8[1], q8[2], q8[3]);
            continue;
         }
         uint32_t *q = p + y * (xfer->stride / 4) + x * 4;
         if (deriv) {
            float f[4];
            memcpy(f, q, sizeof(f));
            printf("  px%02u (%u,%u): %g %g %g %g\n", x + 4 * y, x, y, f[0], f[1], f[2], f[3]);
         } else {
            printf("  px%02u (%u,%u): %10u %10u %10u %10u\n", x + 4 * y, x, y, q[0], q[1], q[2], q[3]);
         }
      }
   pipe->texture_unmap(pipe, xfer);
   pipe->destroy(pipe);
   return 0;
}

static int
run_selftest(struct pipe_screen *screen)
{
   if (!strcmp(selftest, "frag") || !strcmp(selftest, "deriv") || !strcmp(selftest, "fragcoord"))
      return run_selftest_frag(screen);
   const nir_shader_compiler_options *opts =
      screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_COMPUTE);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "air_run_selftest");
   b.shader->info.workgroup_size[0] = 4;
   b.shader->info.workgroup_size[1] = 4;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   nir_def *idx = nir_load_local_invocation_index(&b);
   nir_def *lane = nir_load_subgroup_invocation(&b);
   nir_def *v[8];
   bool shuffle = !strcmp(selftest, "shuffle");
   if (!shuffle) {
      v[0] = lane;
      v[1] = nir_ballot(&b, 1, 32, nir_imm_true(&b));
      v[2] = nir_read_invocation(&b, idx, nir_imm_int(&b, 0));
      v[3] = nir_read_invocation(&b, idx, nir_imm_int(&b, 1));
      v[4] = nir_b2i32(&b, nir_elect(&b, 1));
      v[5] = nir_ballot(&b, 1, 32, nir_ieq_imm(&b, nir_iand_imm(&b, idx, 1), 1));
      v[6] = nir_load_subgroup_size(&b);
      v[7] = idx;
   } else {
      v[0] = lane;
      v[1] = nir_shuffle(&b, idx, nir_iand_imm(&b, nir_iadd_imm(&b, lane, 1), 3));
      v[2] = nir_shuffle(&b, idx, nir_imm_int(&b, 0));
      for (unsigned i = 3; i < 8; i++)
         v[i] = idx;
   }
   for (unsigned i = 0; i < 8; i++)
      nir_store_ssbo(&b, v[i], nir_imm_int(&b, 0),
                     nir_imul_imm(&b, nir_iadd_imm(&b, nir_imul_imm(&b, idx, 8), i), 4),
                     .write_mask = 1, .align_mul = 4);
   NIR_PASS(_, b.shader, nir_lower_system_values);
   static const nir_lower_compute_system_values_options cso = { 0 };
   NIR_PASS(_, b.shader, nir_lower_compute_system_values, &cso);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));

   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   if (!pipe) {
      fprintf(stderr, "air_run: selftest: no context\n");
      return 1;
   }
   void *cso_state = pipe->create_compute_state(pipe, &(struct pipe_compute_state){
      .ir_type = PIPE_SHADER_IR_NIR, .prog = b.shader });
   if (!cso_state) {
      fprintf(stderr, "air_run: selftest: the driver would not make the compute state\n");
      return 1;
   }
   pipe->bind_compute_state(pipe, cso_state);
   const unsigned words = 16 * 8;
   uint32_t fill[16 * 8];
   for (unsigned i = 0; i < words; i++)
      fill[i] = 0xaaaaaaaau;
   struct pipe_resource *buf = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER,
                                                  PIPE_USAGE_STAGING, sizeof(fill));
   pipe_buffer_write(pipe, buf, 0, sizeof(fill), fill);
   struct pipe_shader_buffer sb = { .buffer = buf, .buffer_size = sizeof(fill) };
   pipe->set_shader_buffers(pipe, PIPE_SHADER_COMPUTE, 0, 1, &sb, 1);
   pipe->launch_grid(pipe, &(struct pipe_grid_info){
      .work_dim = 3, .block = { 4, 4, 1 }, .grid = { 1, 1, 1 } });
   finish_or_say_why(screen, pipe, "selftest");
   struct pipe_transfer *xfer;
   uint32_t *p = pipe_buffer_map(pipe, buf, PIPE_MAP_READ, &xfer);
   if (!p) {
      fprintf(stderr, "air_run: selftest: the buffer could not be read back\n");
      return 1;
   }
   printf("air_run: selftest %s on %s, per thread (0xaaaaaaaa = not written):\n", selftest,
          screen->get_name(screen));
   for (unsigned t = 0; t < 16; t++) {
      printf("  t%02u:", t);
      for (unsigned i = 0; i < 8; i++)
         printf(" %10u", p[t * 8 + i]);
      printf("\n");
   }
   pipe->buffer_unmap(pipe, xfer);
   pipe->destroy(pipe);
   return 0;
}

/* 11-29: Metal's fragment [[position]] is at the pixel CENTRE (x + 0.5). Panfrost on v6+ reports
 * integer pixel centres only (fs_coord_pixel_center_integer, no half_integer), so a client whose
 * shader says !pixel_center_integer must add the half itself -- Mesa's GL state tracker does
 * (nir_lower_wpos_center); this path did not, and a8mtl's render test came back half a pixel
 * off on the Mali-G71 (R = x / 4 instead of (x + 0.5) / 4). */
static bool
air_frag_coord_add_half(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_frag_coord)
      return false;
   b->cursor = nir_after_instr(&intr->instr);
   nir_def *half = nir_imm_vec4(b, 0.5f, 0.5f, 0.0f, 0.0f);
   nir_def *pos = nir_fadd(b, &intr->def, nir_trim_vector(b, half, intr->def.num_components));
   nir_def_rewrite_uses_after(&intr->def, pos, pos->parent_instr);
   return true;
}

/* -- 8- and 16-bit values on softpipe (11-29) --------------------------------
 *
 * nir_to_tgsi has no 8- or 16-bit anything: "Unknown NIR opcode: f2f16" / "u2u16"
 * stopped the softpipe reference for 156 of SceneKit's 267 functions, so they came
 * back GPU-ONLY with nothing to compare against. On a screen without them (softpipe
 * here), every 8/16-bit value becomes a 32-bit one holding the SAME BITS in its low
 * 8/16 bits -- one representation whatever the value means, so constants, phis,
 * moves and memory need no type. Each consumer turns the bits into what it reads:
 * a half through UP2H (unpack_half_2x16), a signed int sign-extended, an unsigned
 * one masked; each 16-bit float result is rounded back through PK2H
 * (pack_half_2x16, round to nearest even, as the Mali-G71 rounds), so the reference
 * computes in half precision one operation at a time and not in float.
 * Memory: a narrow load reads its 32-bit word and shifts; a narrow store is two
 * atomics on the word (and-not, or), because the threads next to it own the other
 * half of the same word. Not covered (they still fail, as before): 8/16-bit
 * subgroup and atomic operations, and a half reinterpreted as a ushort through a
 * plain move (bits stay bits, so that one is right by construction anyway).
 */
static unsigned
w_small(struct hash_table *t, nir_def *d)
{
   struct hash_entry *e = _mesa_hash_table_search(t, d);
   return e ? (unsigned)(uintptr_t)e->data : 0;
}

static void
w_mark(struct hash_table *t, nir_def *d, unsigned bits)
{
   _mesa_hash_table_insert(t, d, (void *)(uintptr_t)bits);
}

/* raw bits (low `bits` of a 32-bit value) -> a 32-bit value of base type t */
static nir_def *
w_unpack(nir_builder *b, nir_def *v, nir_alu_type t, unsigned bits)
{
   switch (nir_alu_type_get_base_type(t)) {
   case nir_type_float: {
      nir_def *c[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < v->num_components; i++)
         c[i] = nir_channel(b, nir_unpack_half_2x16(b, nir_channel(b, v, i)), 0);
      return nir_vec(b, c, v->num_components);
   }
   case nir_type_int:
      return nir_ishr_imm(b, nir_ishl_imm(b, v, 32 - bits), 32 - bits);
   case nir_type_bool:
      return v;
   default:
      return nir_iand_imm(b, v, (1u << bits) - 1);
   }
}

/* a 32-bit result of base type t -> raw bits */
static nir_def *
w_pack(nir_builder *b, nir_def *v, nir_alu_type t)
{
   if (nir_alu_type_get_base_type(t) != nir_type_float)
      return v;
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < v->num_components; i++)
      c[i] = nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, v, i), nir_imm_float(b, 0.0f)));
   return nir_vec(b, c, v->num_components);
}

static bool
w_alu(nir_builder *b, nir_alu_instr *alu, struct hash_table *t)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   unsigned dbits = alu->def.bit_size;
   bool dsmall = dbits == 8 || dbits == 16;
   bool any = dsmall;
   for (unsigned i = 0; i < info->num_inputs; i++)
      any |= w_small(t, alu->src[i].src.ssa) != 0;
   if (!any)
      return false;

   b->cursor = nir_before_instr(&alu->instr);
   nir_def *s[NIR_ALU_MAX_INPUTS];
   for (unsigned i = 0; i < info->num_inputs; i++) {
      unsigned sb = w_small(t, alu->src[i].src.ssa);
      s[i] = nir_ssa_for_alu_src(b, alu, i);
      if (sb)
         s[i] = w_unpack(b, s[i], info->input_types[i], sb);
   }

   nir_def *v;
   switch (alu->op) {
   case nir_op_pack_32_2x16_split:
      v = nir_ior(b, s[0], nir_ishl_imm(b, s[1], 16));
      break;
   case nir_op_pack_32_2x16:
      v = nir_ior(b, nir_channel(b, s[0], 0), nir_ishl_imm(b, nir_channel(b, s[0], 1), 16));
      break;
   case nir_op_unpack_32_2x16_split_x:
      v = s[0];
      break;
   case nir_op_unpack_32_2x16_split_y:
      v = nir_ushr_imm(b, s[0], 16);
      break;
   case nir_op_unpack_32_2x16:
      v = nir_vec2(b, s[0], nir_ushr_imm(b, s[0], 16));
      break;
   case nir_op_pack_32_4x8_split:
      v = nir_ior(b, nir_ior(b, s[0], nir_ishl_imm(b, s[1], 8)),
                  nir_ior(b, nir_ishl_imm(b, s[2], 16), nir_ishl_imm(b, s[3], 24)));
      break;
   case nir_op_pack_32_4x8:
      v = nir_ior(b, nir_ior(b, nir_channel(b, s[0], 0), nir_ishl_imm(b, nir_channel(b, s[0], 1), 8)),
                  nir_ior(b, nir_ishl_imm(b, nir_channel(b, s[0], 2), 16),
                          nir_ishl_imm(b, nir_channel(b, s[0], 3), 24)));
      break;
   case nir_op_unpack_32_4x8:
      v = nir_vec4(b, s[0], nir_ushr_imm(b, s[0], 8), nir_ushr_imm(b, s[0], 16),
                   nir_ushr_imm(b, s[0], 24));
      break;
   default:
      if (info->is_conversion) {
         nir_alu_type ti = nir_alu_type_get_base_type(info->input_types[0]);
         nir_alu_type to = nir_alu_type_get_base_type(info->output_type);
         v = nir_type_convert(b, s[0], ti | s[0]->bit_size, to | (dsmall ? 32 : dbits),
                              nir_rounding_mode_undef);
         if (dsmall)
            v = w_pack(b, v, to);
      } else {
         v = nir_build_alu_src_arr(b, alu->op, s);
         nir_alu_instr *n = nir_instr_as_alu(v->parent_instr);
         n->exact = alu->exact;
         n->fp_fast_math = alu->fp_fast_math;
         if (dsmall)
            v = w_pack(b, v, info->output_type);
      }
      break;
   }
   if (dsmall)
      w_mark(t, v, dbits);
   nir_def_rewrite_uses(&alu->def, v);
   nir_instr_remove(&alu->instr);
   return true;
}

/* offset of a narrow memory access, its 32-bit word and the shift into it */
static nir_def *
w_word(nir_builder *b, nir_def *off, unsigned byte, nir_def **shift)
{
   nir_def *o = nir_iadd_imm(b, off, byte);
   *shift = nir_ishl_imm(b, nir_iand_imm(b, o, 3), 3);
   return nir_iand_imm(b, o, ~3);
}

static bool
w_intrinsic(nir_builder *b, nir_intrinsic_instr *intr, struct hash_table *t)
{
   const nir_intrinsic_info *info = &nir_intrinsic_infos[intr->intrinsic];
   bool dsmall = info->has_dest && (intr->def.bit_size == 8 || intr->def.bit_size == 16);
   unsigned dbits = info->has_dest ? intr->def.bit_size : 0;

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_shared:
   case nir_intrinsic_load_scratch:
   case nir_intrinsic_load_constant: {
      if (!dsmall)
         return false;
      bool buf = intr->intrinsic == nir_intrinsic_load_ssbo || intr->intrinsic == nir_intrinsic_load_ubo;
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *off = intr->src[buf ? 1 : 0].ssa;
      if (nir_intrinsic_has_base(intr) && nir_intrinsic_base(intr))
         off = nir_iadd_imm(b, off, nir_intrinsic_base(intr));
      nir_def *c[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < intr->def.num_components; i++) {
         nir_def *sh, *w = w_word(b, off, i * dbits / 8, &sh), *x;
         switch (intr->intrinsic) {
         case nir_intrinsic_load_ssbo:
            x = nir_load_ssbo(b, 1, 32, intr->src[0].ssa, w, .align_mul = 4,
                              .access = nir_intrinsic_access(intr));
            break;
         case nir_intrinsic_load_ubo:
            x = nir_load_ubo(b, 1, 32, intr->src[0].ssa, w, .align_mul = 4, .range_base = 0,
                             .range = ~0);
            break;
         case nir_intrinsic_load_shared:
            x = nir_load_shared(b, 1, 32, w, .base = 0, .align_mul = 4);
            break;
         case nir_intrinsic_load_scratch:
            x = nir_load_scratch(b, 1, 32, w, .align_mul = 4);
            break;
         default:
            x = nir_load_constant(b, 1, 32, w, .base = 0, .range = b->shader->constant_data_size,
                                  .align_mul = 4);
            break;
         }
         c[i] = nir_ushr(b, x, sh);
      }
      nir_def *v = nir_vec(b, c, intr->def.num_components);
      w_mark(t, v, dbits);
      nir_def_rewrite_uses(&intr->def, v);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_store_shared:
   case nir_intrinsic_store_scratch: {
      unsigned sb = w_small(t, intr->src[0].ssa);
      if (!sb)
         return false;
      b->cursor = nir_before_instr(&intr->instr);
      bool ssbo = intr->intrinsic == nir_intrinsic_store_ssbo;
      nir_def *data = intr->src[0].ssa;
      nir_def *off = intr->src[ssbo ? 2 : 1].ssa;
      if (nir_intrinsic_has_base(intr) && nir_intrinsic_base(intr))
         off = nir_iadd_imm(b, off, nir_intrinsic_base(intr));
      unsigned wrmask = nir_intrinsic_write_mask(intr);
      for (unsigned i = 0; i < data->num_components; i++) {
         if (!(wrmask & (1u << i)))
            continue;
         nir_def *sh, *w = w_word(b, off, i * sb / 8, &sh);
         nir_def *mask = nir_ishl(b, nir_imm_int(b, (1u << sb) - 1), sh);
         nir_def *val = nir_ishl(b, nir_iand_imm(b, nir_channel(b, data, i), (1u << sb) - 1), sh);
         if (ssbo) {
            nir_ssbo_atomic(b, 32, intr->src[1].ssa, w, nir_inot(b, mask),
                            .atomic_op = nir_atomic_op_iand);
            nir_ssbo_atomic(b, 32, intr->src[1].ssa, w, val, .atomic_op = nir_atomic_op_ior);
         } else if (intr->intrinsic == nir_intrinsic_store_shared) {
            nir_shared_atomic(b, 32, w, nir_inot(b, mask), .atomic_op = nir_atomic_op_iand, .base = 0);
            nir_shared_atomic(b, 32, w, val, .atomic_op = nir_atomic_op_ior, .base = 0);
         } else {
            nir_def *old = nir_load_scratch(b, 1, 32, w, .align_mul = 4);
            nir_store_scratch(b, nir_ior(b, nir_iand(b, old, nir_inot(b, mask)), val), w,
                              .align_mul = 4, .write_mask = 1);
         }
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      break;
   }

   bool progress = false;
   /* a typed data source (store_output, image stores): turn the bits into the type */
   if (nir_intrinsic_has_src_type(intr)) {
      int d = intr->intrinsic == nir_intrinsic_store_output ? 0 :
              (info->num_srcs > 3 ? 3 : -1);
      unsigned sb = d >= 0 ? w_small(t, intr->src[d].ssa) : 0;
      if (sb) {
         b->cursor = nir_before_instr(&intr->instr);
         nir_alu_type st = nir_alu_type_get_base_type(nir_intrinsic_src_type(intr));
         nir_src_rewrite(&intr->src[d], w_unpack(b, intr->src[d].ssa, st, sb));
         nir_intrinsic_set_src_type(intr, st | 32);
         progress = true;
      }
   }
   /* a typed result (inputs, image loads): read 32 bits of the type, keep the bits */
   if (dsmall && nir_intrinsic_has_dest_type(intr)) {
      nir_alu_type dt = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
      intr->def.bit_size = 32;
      nir_intrinsic_set_dest_type(intr, dt | 32);
      b->cursor = nir_after_instr(&intr->instr);
      nir_def *v = w_pack(b, &intr->def, dt);
      if (v != &intr->def) {
         nir_def_rewrite_uses_after(&intr->def, v, v->parent_instr);
         w_mark(t, v, dbits);
      } else {
         w_mark(t, &intr->def, dbits);
      }
      progress = true;
   }
   return progress;
}

static bool
w_tex(nir_builder *b, nir_tex_instr *tex, struct hash_table *t)
{
   bool progress = false;
   b->cursor = nir_before_instr(&tex->instr);
   for (unsigned i = 0; i < tex->num_srcs; i++) {
      unsigned sb = w_small(t, tex->src[i].src.ssa);
      if (!sb)
         continue;
      nir_src_rewrite(&tex->src[i].src,
                      w_unpack(b, tex->src[i].src.ssa, nir_tex_instr_src_type(tex, i), sb));
      progress = true;
   }
   unsigned dbits = tex->def.bit_size;
   if (dbits == 8 || dbits == 16) {
      nir_alu_type dt = nir_alu_type_get_base_type(tex->dest_type);
      tex->def.bit_size = 32;
      tex->dest_type = dt | 32;
      b->cursor = nir_after_instr(&tex->instr);
      nir_def *v = w_pack(b, &tex->def, dt);
      if (v != &tex->def) {
         nir_def_rewrite_uses_after(&tex->def, v, v->parent_instr);
         w_mark(t, v, dbits);
      } else {
         w_mark(t, &tex->def, dbits);
      }
      progress = true;
   }
   return progress;
}

static bool
air_widen_small(nir_shader *nir)
{
   bool progress = false;
   struct hash_table *t = _mesa_pointer_hash_table_create(NULL);
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            switch (instr->type) {
            case nir_instr_type_load_const: {
               nir_load_const_instr *lc = nir_instr_as_load_const(instr);
               unsigned bits = lc->def.bit_size;
               if (bits != 8 && bits != 16)
                  break;
               b.cursor = nir_before_instr(instr);
               nir_const_value c[NIR_MAX_VEC_COMPONENTS];
               for (unsigned i = 0; i < lc->def.num_components; i++)
                  c[i] = nir_const_value_for_uint(nir_const_value_as_uint(lc->value[i], bits), 32);
               nir_def *v = nir_build_imm(&b, lc->def.num_components, 32, c);
               w_mark(t, v, bits);
               nir_def_rewrite_uses(&lc->def, v);
               nir_instr_remove(instr);
               progress = true;
               break;
            }
            case nir_instr_type_undef: {
               nir_undef_instr *u = nir_instr_as_undef(instr);
               if (u->def.bit_size == 8 || u->def.bit_size == 16) {
                  w_mark(t, &u->def, u->def.bit_size);
                  u->def.bit_size = 32;
                  progress = true;
               }
               break;
            }
            case nir_instr_type_phi: {
               nir_phi_instr *phi = nir_instr_as_phi(instr);
               if (phi->def.bit_size == 8 || phi->def.bit_size == 16) {
                  w_mark(t, &phi->def, phi->def.bit_size);
                  phi->def.bit_size = 32;
                  progress = true;
               }
               break;
            }
            case nir_instr_type_alu:
               progress |= w_alu(&b, nir_instr_as_alu(instr), t);
               break;
            case nir_instr_type_intrinsic:
               progress |= w_intrinsic(&b, nir_instr_as_intrinsic(instr), t);
               break;
            case nir_instr_type_tex:
               progress |= w_tex(&b, nir_instr_as_tex(instr), t);
               break;
            default:
               break;
            }
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   _mesa_hash_table_destroy(t, NULL);
   return progress;
}

/* Metal pairs any texture with any sampler; TGSI has one index for both, and
 * nir_to_tgsi takes the SAMPLER's (ureg_DECL_sampler(sampler_index)), so softpipe
 * sampled view 0 -- unbound, zeros -- where cube_blur_h3 samples texture 1 with
 * its sampler 0. On softpipe the tex instruction takes the texture's index, and
 * the slot of that index is given the sampler state the shader named
 * (sp_sampler_of_texture, read where the sampler states are made). A texture
 * sampled through two different samplers keeps the first one. (11-29) */
#define SP_MAX_SLOTS 32
static int sp_sampler_of_texture[SP_MAX_SLOTS];

static void
sp_reset_sampler_map(void)
{
   for (unsigned i = 0; i < SP_MAX_SLOTS; i++)
      sp_sampler_of_texture[i] = -1;
}

static unsigned
sp_sampler_slot(unsigned texture_slot)
{
   return texture_slot < SP_MAX_SLOTS && sp_sampler_of_texture[texture_slot] >= 0
             ? (unsigned)sp_sampler_of_texture[texture_slot] : texture_slot;
}

static bool
air_sp_tex_own_sampler(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->texture_index == tex->sampler_index || tex->texture_index >= SP_MAX_SLOTS)
      return false;
   /* a read with no sampler (txf, txs, ...) still goes through TGSI's one index:
    * scn_depth_minmax_tail read texture 1 as view 0 and summed zeros */
   if (nir_tex_instr_need_sampler(tex) && sp_sampler_of_texture[tex->texture_index] < 0)
      sp_sampler_of_texture[tex->texture_index] = tex->sampler_index;
   tex->sampler_index = tex->texture_index;
   return true;
}

/* Scratch (a function's local arrays, laid out by the frontend) is a backend
 * feature nir_to_tgsi does not have ("Unknown intrinsic: load_scratch", ~40 of
 * SceneKit's functions). TGSI does have indexed temporaries, so on softpipe the
 * scratch becomes one local array of 32-bit words and each access a deref of word
 * offset/4 -- after air_widen_small, which has already made every narrow access a
 * whole-word one. uclz rides along: no TGSI opcode either. (11-29) */
static bool
air_sp_scratch_to_array(nir_shader *nir)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      nir_variable *arr = NULL;
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_irem) {
               /* no TGSI opcode either: a - b * (a / b), C's sign rule (adaptative_lum) */
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               b.cursor = nir_before_instr(instr);
               nir_def *x = nir_ssa_for_alu_src(&b, alu, 0), *y = nir_ssa_for_alu_src(&b, alu, 1);
               nir_def_replace(&alu->def, nir_isub(&b, x, nir_imul(&b, nir_idiv(&b, x, y), y)));
               progress = true;
               continue;
            }
            if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_uclz &&
                nir_instr_as_alu(instr)->def.bit_size == 32) {
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               b.cursor = nir_before_instr(instr);
               nir_def *x = nir_ssa_for_alu_src(&b, alu, 0);
               nir_def *v = nir_bcsel(&b, nir_ieq_imm(&b, x, 0), nir_imm_int(&b, 32),
                                      nir_isub(&b, nir_imm_int(&b, 31), nir_ufind_msb(&b, x)));
               nir_def_replace(&alu->def, v);
               progress = true;
               continue;
            }
            if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_bit_count &&
                nir_ssa_alu_instr_src_components(nir_instr_as_alu(instr), 0) &&
                nir_instr_as_alu(instr)->src[0].src.ssa->bit_size == 64) {
               /* no 64-bit bit count in TGSI: the two halves' counts added (MPSCore
                * bitwisePopcount_*64) */
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               b.cursor = nir_before_instr(instr);
               nir_def *x = nir_ssa_for_alu_src(&b, alu, 0);
               nir_def *v = nir_iadd(&b, nir_bit_count(&b, nir_unpack_64_2x32_split_x(&b, x)),
                                     nir_bit_count(&b, nir_unpack_64_2x32_split_y(&b, x)));
               nir_def_replace(&alu->def, nir_u2uN(&b, v, alu->def.bit_size));
               progress = true;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            bool load = intr->intrinsic == nir_intrinsic_load_scratch;
            if (!load && intr->intrinsic != nir_intrinsic_store_scratch)
               continue;
            nir_def *data = load ? &intr->def : intr->src[0].ssa;
            if (data->bit_size == 64) {
               /* 64-bit: two words each, low first (MPSCore constant_*64) */
               if (!arr) {
                  unsigned words = MAX2(DIV_ROUND_UP(nir->scratch_size, 4), 1);
                  arr = nir_local_variable_create(impl, glsl_array_type(glsl_uint_type(), words, 4),
                                                  "air_scratch");
               }
               b.cursor = nir_before_instr(instr);
               nir_def *off = intr->src[load ? 0 : 1].ssa;
               nir_deref_instr *root = nir_build_deref_var(&b, arr);
#define SPW(k) nir_build_deref_array(&b, root, nir_ushr_imm(&b, nir_iadd_imm(&b, off, (k)), 2))
               if (load) {
                  nir_def *c[NIR_MAX_VEC_COMPONENTS];
                  for (unsigned i = 0; i < data->num_components; i++)
                     c[i] = nir_pack_64_2x32_split(&b, nir_load_deref(&b, SPW(8 * i)),
                                                   nir_load_deref(&b, SPW(8 * i + 4)));
                  nir_def_replace(&intr->def, nir_vec(&b, c, data->num_components));
               } else {
                  unsigned wrmask = nir_intrinsic_write_mask(intr);
                  for (unsigned i = 0; i < data->num_components; i++)
                     if (wrmask & (1u << i)) {
                        nir_def *ch = nir_channel(&b, data, i);
                        nir_store_deref(&b, SPW(8 * i), nir_unpack_64_2x32_split_x(&b, ch), 1);
                        nir_store_deref(&b, SPW(8 * i + 4), nir_unpack_64_2x32_split_y(&b, ch), 1);
                     }
                  nir_instr_remove(instr);
               }
#undef SPW
               progress = true;
               continue;
            }
            if (data->bit_size != 32)
               continue;
            if (!arr) {
               unsigned words = MAX2(DIV_ROUND_UP(nir->scratch_size, 4), 1);
               arr = nir_local_variable_create(impl, glsl_array_type(glsl_uint_type(), words, 4),
                                               "air_scratch");
            }
            b.cursor = nir_before_instr(instr);
            nir_def *off = intr->src[load ? 0 : 1].ssa;
            nir_deref_instr *root = nir_build_deref_var(&b, arr);
            if (load) {
               nir_def *c[NIR_MAX_VEC_COMPONENTS];
               for (unsigned i = 0; i < data->num_components; i++)
                  c[i] = nir_load_deref(&b, nir_build_deref_array(&b, root,
                                        nir_ushr_imm(&b, nir_iadd_imm(&b, off, 4 * i), 2)));
               nir_def_replace(&intr->def, nir_vec(&b, c, data->num_components));
            } else {
               unsigned wrmask = nir_intrinsic_write_mask(intr);
               for (unsigned i = 0; i < data->num_components; i++)
                  if (wrmask & (1u << i))
                     nir_store_deref(&b, nir_build_deref_array(&b, root,
                                     nir_ushr_imm(&b, nir_iadd_imm(&b, off, 4 * i), 2)),
                                     nir_channel(&b, data, i), 1);
               nir_instr_remove(instr);
            }
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   return progress;
}

/* Metal has no implicit LOD in a kernel: sample() there reads level 0. A compute
 * shader's `tex` asks softpipe for derivatives it does not have (no quads in a
 * dispatch), and the sample came back 0 -- cube_blur_h3 wrote 0 where the Mali-G71
 * wrote texture 1's texels. txl with lod 0 says what Metal means. (11-29, softpipe
 * only: the GPU path already reads level 0, and the textures here have one level.) */
static bool
air_compute_tex_lod0(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->op != nir_texop_tex)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   tex->op = nir_texop_txl;
   nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0f));
   return true;
}

static void
finalize_for_gallium(nir_shader *nir, struct pipe_screen *screen)
{
   /* A fragment shader's [[position]]: the frontend hands it over as a system-value
    * variable, because that is the one form both of these drivers can be served from
    * (the long version is beside air.position in air_to_nir.c). freedreno sets
    * pipe_caps.fs_position_is_sysval and wants the intrinsic; softpipe does not set it
    * and reads (0,0,0,0) from the intrinsic, because nothing fills TGSI's system values
    * for a fragment shader. For such a screen the variable becomes an input varying
    * here -- and then needs a driver_location, which nothing else would give it.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && !screen->caps.fs_position_is_sysval) {
      static const struct nir_lower_sysvals_to_varyings_options pos_opts = {
         .frag_coord = true,
      };
      if (nir_lower_sysvals_to_varyings(nir, &pos_opts)) {
         nir_foreach_shader_in_variable(var, nir)
            if (var->data.location == VARYING_SLOT_POS)
               var->data.driver_location = nir->num_inputs++;
      }
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   if (nir->info.stage == MESA_SHADER_FRAGMENT && !nir->info.fs.pixel_center_integer &&
       screen->caps.fs_coord_pixel_center_integer && !screen->caps.fs_coord_pixel_center_half_integer)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, air_frag_coord_add_half,
               nir_metadata_control_flow, NULL);
   /* An options struct of all-false and not NULL, which are not the same thing
    * here and the difference is a trap. nir_lower_system_values *introduces*
    * load_base_workgroup_id when it lowers SYSTEM_VALUE_WORKGROUP_ID, and the
    * only thing that removes it again is
    *
    *     if (options && !options->has_base_workgroup_id)
    *        return nir_imm_zero(...);
    *
    * so NULL reads as "the driver has base workgroup ids" -- the opposite of
    * what a harness wants -- and the intrinsic survives into the backend. With
    * softpipe that is an assertion in nir_to_tgsi rather than a message, and it
    * stopped every kernel that asks for its workgroup id. Zero is also the
    * right answer here: this dispatches one workgroup from the origin.
    */
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_options);
   /*
    * nir_lower_io_use_interpolated_input_intrinsics, and WITHOUT it every varying
    * was FLAT on the Adreno while softpipe interpolated it. Mesa's own comment on the
    * flag says exactly why: without it nir_lower_io "generates regular load_input
    * intrinsics and interpolation information must be inferred from the list of input
    * nir_variables" -- and the two consumers infer it from different places.
    * nir_to_tgsi declares each FS input from its variable's data.interpolation (SMOOTH,
    * as the frontend sets it), so softpipe was right by accident; ir3's setup_input
    * does `so->inputs[n].flat = !coord` and only builds `coord` for
    * load_interpolated_input, so a plain load_input is flat, full stop.
    *
    * What that cost: the one draw in this project whose varying actually varies --
    * Apple's texturedVertex2D handing a texcoord to texturedFragment2D* -- read the
    * provoking vertex's texcoord at every fragment on the phone, and the picture looked
    * VERTICALLY FLIPPED for three boots (docs/metal.md 10.26, 10.32). It is not flipped.
    * The quad's pixel (0,0) sits in the triangle whose last vertex carries uv (0,1), so
    * flat shading hands it texel (0,3) -- `100 203 303 400`, bit for bit the number the
    * device printed, and reproduced here on softpipe by forcing INTERP_MODE_FLAT.
    *
    * Why nothing caught it: the 255 fragment shaders compared pixel by pixel are drawn
    * over the generated vertex stage, which gives every vertex the SAME texcoord -- flat
    * and smooth are identical over a constant. And ir3_compiler, the tool the corpus's
    * "compiles through ir3" column comes from, passes this flag already
    * (tools/mesa/air-ir3.patch): the tool was lowering correctly while the two harnesses
    * that actually draw were not.
    */
   /* 11-29: panfrost sets viewport_transform_lowered: the vertex shader itself must apply the
    * viewport, as libredwoodair does here (air_metal.c). Without it the quad's clip-space
    * corners (-1..1) reached the Mali as WINDOW coordinates, a square around the origin that
    * covers pixel (0,0) only: every air_run draw on the Mali shaded that one pixel
    * (--selftest fragcoord, AIR_RUN_ALL_PIXELS), and the comparisons, which read pixel (0,0),
    * could not see it. softpipe does not set the cap. */
   if (nir->info.stage == MESA_SHADER_VERTEX && screen->caps.viewport_transform_lowered) {
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, nir, nir_lower_viewport_transform);
   }
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   /* What Mesa's state tracker does before it hands a shader to a driver, and the
    * harness did not: the quad vertex shader is built with nir_builder, which never sets
    * info.inputs_read, so panfrost emitted ZERO attribute descriptors ("Attribute count: 0",
    * the attribute table at the sampler table's address in the 11-29 trace) for a shader that
    * loads attribute 0, and the Mali-G71 sat on that load until the kernel gave up after a
    * second (test 1, clearFragment01: "a job on slot 1 did not finish ... status=0x8").
    * Gathered last, after every lowering above changed what the shader reads. */
   /* After nir_lower_io, so inputs and outputs are typed intrinsics by now. */
   if (!strcmp(screen->get_name(screen), "softpipe")) {
      if (nir->info.stage == MESA_SHADER_COMPUTE)
         NIR_PASS(_, nir, nir_shader_instructions_pass, air_compute_tex_lod0, nir_metadata_control_flow, NULL);
      NIR_PASS(_, nir, nir_shader_instructions_pass, air_sp_tex_own_sampler,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, nir, air_widen_small);
      NIR_PASS(_, nir, air_sp_scratch_to_array);
   }
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

/* -- compute ---------------------------------------------------------------
 *
 * A kernel writes through pointers instead of returning anything, so what is
 * read back is a device buffer. Two rules decide whether that readback is
 * evidence, and both come from the same mistake made three times with
 * textures: a test can pass for the wrong reason, and the way to stop it is
 * to make every input distinguishable so any confusion gives a wrong number
 * rather than the right one.
 *
 *   - the grid is more than one thread, and every element of the output is
 *     printed, not just the first. With one thread, or one element looked at,
 *     a wrong workgroup index or a wrong global id reads correct.
 *   - the input buffers vary with position (the same (i * 7 + 13) & 0xff
 *     pattern), so a thread reading the wrong offset produces a wrong value
 *     and not a plausible one.
 *
 * A kernel of Apple's that uses atomics and produces sensible numbers here is
 * evidence that it ran and no evidence about atomicity: a sum written by
 * threads that never raced looks exactly like a sum written by threads that
 * did. The kernel that can tell them apart is written for the purpose rather
 * than Apple's -- tools/air/atomiccheck.py, which makes each thread report the
 * value its own fetch_add returned, so the sixteen of them must be 0..15 with
 * nothing repeated whatever order the threads ran in. Even that is only
 * evidence of atomicity where the threads really do run at once, which here
 * they need not.
 */
#define GRID 4

/* The threadgroup this harness dispatches. 4x4x1 by default, because a grid with more than
 * one thread in two dimensions is what makes a wrong index show, and --block X,Y,Z because
 * some kernels are written for a particular one and say so in their own code: both fbs_pcg_*
 * kernels end with `if (tid == 0)` summing 128 entries of a threadgroup array, which is a
 * 128x1x1 reduction. Under 4x4x1 four threads have tid == 0 -- Metal's scalar
 * thread_position_in_threadgroup is the x component, not the flattened index -- so four of
 * them run the whole reduction over the four entries this shape writes, and the word they
 * add up is a property of the dispatch rather than of the kernel (docs/dev/air.md section 5).
 */
static unsigned block[3] = { GRID, GRID, 1 };
/* 12-01: --grid X,Y,Z threadgroups (default one): a multi-workgroup dispatch, for kernels
 * whose threadgroups talk to each other (MPSCore single_pass_scan_*'s decoupled look-back) */
static unsigned grid_groups[3] = { 1, 1, 1 };

#define MAX_IMG 16

/* The shape of each image a kernel touches, read off the intrinsics the
 * frontend emitted rather than off the Metal type name.
 *
 * air.read_texture_* and air.write_texture_* become nir_image_load and
 * nir_image_store (air_intrinsics.c), not texture instructions, so they want
 * PIPE_BIND_SHADER_IMAGE and set_shader_images and not a sampler view -- which
 * is why the draw path's texture code cannot simply be reused here.
 *
 * Per binding and not one format for the kernel: BlitLumaKernel_Unorm reads a
 * uint image and writes a half one, so a single format would be right for one
 * of its two images and quietly wrong for the other. The binding is src[0] and
 * the frontend always emits it as an immediate, so it can be read here.
 */
/* 11-29: whether each image / texture slot is an array, beside the dim the shapes
 * functions return (kept out of their signatures: one more parallel array) */
static bool img_is_array[MAX_IMG], tex_is_array[MAX_IMG];

static void
image_shapes(nir_shader *cs, enum pipe_format fmt[MAX_IMG], bool isf[MAX_IMG],
             enum glsl_sampler_dim dim[MAX_IMG], bool seen[MAX_IMG], unsigned *num)
{
   nir_foreach_function_impl(impl, cs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            nir_alu_type t;
            if (in->intrinsic == nir_intrinsic_image_load)
               t = nir_intrinsic_dest_type(in);
            else if (in->intrinsic == nir_intrinsic_image_store)
               t = nir_intrinsic_src_type(in);
            else
               continue;
            if (!nir_src_is_const(in->src[0]))
               continue;   /* a computed binding; refused by the caller's count */
            unsigned b = nir_src_as_uint(in->src[0]);
            if (b >= MAX_IMG || seen[b])
               continue;
            /* The WIDTH as well as the base type.
             *
             * A 32-bit format for a 16-bit store is not a conversion, it is a
             * descriptor that disagrees with the instruction: ir3 emits
             * `stib.b.typed.2d.u16.4` from air.write_texture_2d.v4f16 and the
             * image it is given says 32 bits per component. MetalFaceMask_DrawSpans
             * is that case -- it declares texture2d<half, write> -- and it is the
             * kernel whose dispatch took a whole boot with it in
             * logs/070755-run.log, printing its bindings and then nothing at all.
             * 22 kernels of the corpus emit a narrow typed image store, so this is
             * not one shader's accident. GL has no 16-bit image store, which is why
             * neither Mesa nor this harness had met it; the draw path already picks
             * the narrow format when a fragment shader returns halves.
             */
            unsigned bits = nir_alu_type_get_type_size(t);

            switch (nir_alu_type_get_base_type(t)) {
            case nir_type_int:
               fmt[b] = bits == 16 ? PIPE_FORMAT_R16G16B16A16_SINT
                      : bits == 8  ? PIPE_FORMAT_R8G8B8A8_SINT
                                   : PIPE_FORMAT_R32G32B32A32_SINT;
               isf[b] = false;
               break;
            case nir_type_uint:
               fmt[b] = bits == 16 ? PIPE_FORMAT_R16G16B16A16_UINT
                      : bits == 8  ? PIPE_FORMAT_R8G8B8A8_UINT
                                   : PIPE_FORMAT_R32G32B32A32_UINT;
               isf[b] = false;
               break;
            default:
               fmt[b] = bits == 16 ? PIPE_FORMAT_R16G16B16A16_FLOAT
                                   : PIPE_FORMAT_R32G32B32A32_FLOAT;
               isf[b] = true;
               break;
            }
            dim[b] = nir_intrinsic_image_dim(in);
            img_is_array[b] = nir_intrinsic_image_array(in);
            seen[b] = true;
            *num = MAX2(*num, b + 1);
         }
      }
   }
}

/* The same, for the read-only textures a kernel fetches from. A texture is an
 * AIR_RESOURCE_IMAGE only when it is written (air_to_nir.c): a read-only one
 * stays a texture and Metal's read() on it becomes a txf, a texture fetch, so
 * it needs a sampler view even inside a compute shader. BlitKernel_Unorm has
 * one of each -- a txf from its source and an image_store to its destination --
 * and binding only the image left the fetch reading nothing.
 */
static void
texture_shapes(nir_shader *cs, enum pipe_format fmt[MAX_IMG], bool isf[MAX_IMG],
               enum glsl_sampler_dim dim[MAX_IMG], bool seen[MAX_IMG], unsigned *num)
{
   nir_foreach_function_impl(impl, cs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            unsigned b = t->texture_index;
            if (b >= MAX_IMG || seen[b])
               continue;
            switch (nir_alu_type_get_base_type(t->dest_type)) {
            case nir_type_int:
               fmt[b] = PIPE_FORMAT_R32G32B32A32_SINT; isf[b] = false; break;
            case nir_type_uint:
               fmt[b] = PIPE_FORMAT_R32G32B32A32_UINT; isf[b] = false; break;
            default:
               fmt[b] = PIPE_FORMAT_R32G32B32A32_FLOAT; isf[b] = true; break;
            }
            dim[b] = t->sampler_dim;
            tex_is_array[b] = t->is_array;
            seen[b] = true;
            *num = MAX2(*num, b + 1);
         }
      }
   }
}

/* Wait for the work to finish, and say so when it does not.
 *
 * This matters more than it looks. On 20 October a dispatch hung the GPU --
 * our own driver said "gpu: no answer: submission 2 is the last, the core has
 * done 1" -- and every dispatch for the rest of that boot was accepted,
 * returned, and did nothing. air_run did not wait on a fence, so it printed
 * the buffer it had filled itself as though the GPU had answered: a page of
 * numbers that were a statement about the harness and not about the shader.
 * 21 of the 47 kernels of one run were vacuous that way before anyone noticed
 * (docs/dev/air.md section 5).
 *
 * The hang itself turned out to be this harness too: the kernels that did it
 * loop until a buffer value they were never given, and the fill is a byte
 * pattern. So the message below leads with that rather than with the GPU.
 *
 * So the fence is waited on with a timeout, and a timeout is reported as
 * loudly as a crash. A dispatch nobody waited for is not a measurement.
 */
static bool
finish_or_say_why(struct pipe_screen *screen, struct pipe_context *pipe, const char *what)
{
   struct pipe_fence_handle *fence = NULL;
   pipe->flush(pipe, &fence, 0);
   if (!fence) {
      printf("air_run: the driver gave no fence for the %s, so nothing here waited for "
             "the GPU and the numbers below may be the fill\n", what);
      return true;
   }
   bool done = screen->fence_finish(screen, NULL, fence, 2000000000ull); /* 2 s */
   screen->fence_reference(screen, &fence, NULL);
   if (!done)
      printf("air_run: THE GPU DID NOT FINISH the %s within two seconds. Everything below is "
             "what this harness wrote, not what the shader computed. The likeliest reason is "
             "this harness: a kernel whose buffers carry counts, indices or sentinels is being "
             "given (i * 7 + 13) & 0xff, and a loop that leaves on a value it was never given "
             "does not leave at all -- both kernels measured this way turned out to be exactly "
             "that (docs/dev/air.md section 5). And one timeout wedges this GPU for the rest of the "
             "boot, so every later run in it is vacuous too.\n", what);
   return done;
}

/* What a shader's own sampler says, in one line. Printed rather than assumed:
 * the ten modules of the corpus that carry one have no reference to be checked
 * against, so the only thing a reader can verify is that the harness bound
 * what the word says.
 */
static void
print_own_sampler(unsigned slot, const struct air_sampler_state *a, bool compares)
{
   static const char *const addr[] = { "clamp_to_zero", "clamp_to_edge", "repeat",
                                       "mirrored_repeat", "clamp_to_border" };
   static const char *const filt[] = { "nearest", "linear", "bicubic" };
   /* Metal's compare_func, in its own order: `none` at 0 and `never` at 8, which is
    * the value Apple's default carries (docs/dev/air.md 3.3).
    */
   static const char *const cmp[] = { "none", "less", "less_equal", "greater",
                                      "greater_equal", "equal", "not_equal", "always",
                                      "never" };
   printf("air_run: sampler %u is the shader's own: %s/%s filtering, %s addressing, "
          "%s coordinates, compare_func::%s%s\n", slot,
          filt[a->mag_filter % ARRAY_SIZE(filt)], filt[a->min_filter % ARRAY_SIZE(filt)],
          addr[a->address[0] % ARRAY_SIZE(addr)],
          a->pixel_coord ? "pixel" : "normalized",
          a->compare_func < ARRAY_SIZE(cmp) ? cmp[a->compare_func] : "?",
          compares ? " APPLIED (a shadow sample reads this slot)"
                   : " not read (nothing samples this slot with a comparison)");
}

/* The depth texel a shadow sample reads, which is the only pattern that fits.
 *
 * A depth format is normalised to [0, 1] and this harness's colour pattern starts at
 * 100, so the two cannot be the same rule. (x + TEX_SIZE*y) / 16 gives sixteen
 * distinct values over a 4x4 texture, every one exactly representable in binary32 and
 * every one a different answer -- so a comparison that read the wrong texel answers
 * differently, and a reference landing between two of them is exact on both sides.
 * tools/air/sampcheck.py computes its expectations from this same expression.
 */
static float
depth_texel_value(unsigned x, unsigned y)
{
   return (float)(x + TEX_SIZE * y) / 16.0f;
}

/* Which sampler slots a shadow texture instruction reads, out of the translated
 * shader itself.
 *
 * Metal decides AT THE SAMPLE CALL that a comparison happens: sample() and
 * sample_compare() are two instructions over one sampler, and the sampler word
 * only says WHICH comparison. Gallium decides it in the sampler state, through
 * pipe_sampler_state.compare_mode, and softpipe compares on every sample of a
 * sampler that has it set (sp_tex_sample.c: `if (compare_mode != NONE)
 * sample_compare(...)`). So switching it on for a slot a plain sample() reads
 * would turn every texel into a 0 or a 1, and leaving it off for a slot a
 * sample_compare() reads would return the texel instead of the comparison.
 * Exactly these slots, and the shader is the only thing that knows which.
 *
 * On the Adreno the same two lines mean something slightly different and the
 * answer is the same: a6xx has no compare-enable bit at all, only
 * A6XX_TEX_SAMP_1_COMPARE_FUNC, which fd6_sampler_state_create writes only when
 * compare_mode is set -- and the hardware reads it only for the shadow form of
 * the sample instruction, which ir3 selects from nir_tex_instr::is_shadow
 * (IR3_INSTR_S). So the field has to be programmed for these slots, and
 * programming it for the others would be harmless there and wrong here.
 */
static void
compare_sampled_slots(nir_shader *s, bool *slot, unsigned count)
{
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            if (t->is_shadow && t->sampler_index < count)
               slot[t->sampler_index] = true;
         }
      }
   }
}

/* A comparison through a sampler whose own word says `compare_func::none`,
 * refused by name and in the same words air_metal.c's bind_stage refuses it.
 *
 * MTLCompareFunction has eight values and no "not configured", so `none` --
 * value 0 of the shader word's nine -- has no API spelling and arrives at a
 * driver as Never, which is MTLSamplerDescriptor's own default and is right for
 * the plain sample that is all either can do. A COMPARISON is where the two
 * part company: AGX keeps its NONE and its NEVER apart (AGXCompilerCore's
 * _AGCCompareFunction), and what it does differently is not readable from here.
 * Answering such a sample as `never` would be a harness quietly agreeing with
 * itself where the library this is a reference for says no.
 */
static bool
compare_without_a_function(const struct air_shader_info *info,
                           const bool *compare_slot, unsigned count,
                           const char *name)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->kind != AIR_RESOURCE_SAMPLER || !r->inline_sampler)
         continue;
      if (r->index >= count || !compare_slot[r->index])
         continue;
      if (r->sampler.compare_func != 0)
         continue;
      fprintf(stderr, "air_run: %s samples sampler %u with a comparison and its own "
                      "word says compare_func::none, which is not one of "
                      "MTLCompareFunction's eight: a sampler that was not made to "
                      "compare\n", name, r->index);
      return true;
   }
   return false;
}

/* The sampler state a shader declared for itself, as Gallium wants it.
 *
 * Metal's clamp_to_zero is a wrap mode and not a border colour: outside the
 * texture it reads transparent black, in every channel including alpha, and
 * the border colour is not configurable for it. Gallium has no such mode, so
 * it becomes CLAMP_TO_BORDER with a zero border -- which is the same thing and
 * is worth writing down, because the obvious reading of that enum value is
 * clamp_to_border with a default border, and one of Apple's own binaries
 * prints it that way (nir_air.h).
 *
 * Fields with no Gallium equivalent, or none this harness can honour, are left
 * at the default and named by the caller rather than silently dropped:
 * bicubic filtering and the reduction mode AGX itself does not read.
 *
 * The comparison function is honoured, and only for the slots a shadow
 * instruction reads -- `compares`, from compare_sampled_slots above. Its own
 * enumeration is not MTLCompareFunction's and not Gallium's: in the word 0 is
 * `none` and `never` is 8, which is the value Apple's own default carries, so
 * every `constexpr sampler` that names no compare_func arrives here with 8 and
 * must mean no comparison rather than an unknown one.
 */
static struct pipe_sampler_state
sampler_from_air(const struct air_sampler_state *a, bool compares)
{
   static const unsigned wrap[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [AIR_SAMPLER_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [AIR_SAMPLER_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [AIR_SAMPLER_MIRRORED_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [AIR_SAMPLER_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   static const unsigned filt[] = {
      [AIR_SAMPLER_NEAREST] = PIPE_TEX_FILTER_NEAREST,
      [AIR_SAMPLER_LINEAR] = PIPE_TEX_FILTER_LINEAR,
      [AIR_SAMPLER_BICUBIC] = PIPE_TEX_FILTER_LINEAR,
   };
   static const unsigned mip[] = {
      [AIR_SAMPLER_MIP_NONE] = PIPE_TEX_MIPFILTER_NONE,
      [AIR_SAMPLER_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [AIR_SAMPLER_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };
   struct pipe_sampler_state st = {
      .wrap_s = wrap[a->address[0] % ARRAY_SIZE(wrap)],
      .wrap_t = wrap[a->address[1] % ARRAY_SIZE(wrap)],
      .wrap_r = wrap[a->address[2] % ARRAY_SIZE(wrap)],
      .mag_img_filter = filt[a->mag_filter % ARRAY_SIZE(filt)],
      .min_img_filter = filt[a->min_filter % ARRAY_SIZE(filt)],
      .min_mip_filter = mip[a->mip_filter % ARRAY_SIZE(mip)],
      .unnormalized_coords = a->pixel_coord,
      .max_anisotropy = a->max_anisotropy > 1 ? a->max_anisotropy : 0,
      .min_lod = _mesa_half_to_float(a->lod_min),
      .max_lod = _mesa_half_to_float(a->lod_max),
   };
   /* The comparison, where the shader asked for one. The table is the one in
    * air_metal.c's sampler_state_from_air -- MTLCompareFunction and
    * PIPE_FUNC_x run in the same order, so one table serves both -- and it is
    * written out here rather than cast because 2 `less_equal` would arrive as
    * PIPE_FUNC_EQUAL and 3 `greater` as PIPE_FUNC_LEQUAL, which is the
    * opposite comparison and still a picture.
    */
   if (compares) {
      static const unsigned func[] = {
         [0] = PIPE_FUNC_NEVER,     /* none: no MTLCompareFunction has a name for it */
         [1] = PIPE_FUNC_LESS,      /* less */
         [2] = PIPE_FUNC_LEQUAL,    /* less_equal */
         [3] = PIPE_FUNC_GREATER,   /* greater */
         [4] = PIPE_FUNC_GEQUAL,    /* greater_equal */
         [5] = PIPE_FUNC_EQUAL,     /* equal */
         [6] = PIPE_FUNC_NOTEQUAL,  /* not_equal */
         [7] = PIPE_FUNC_ALWAYS,    /* always */
         [8] = PIPE_FUNC_NEVER,     /* never */
      };
      st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
      st.compare_func = func[a->compare_func % ARRAY_SIZE(func)];
   }

   /* Metal's border_color: 0 transparent black, 1 opaque black, 2 opaque white.
    * clamp_to_zero does not read it -- it is transparent black by definition.
    */
   if (a->address[0] == AIR_SAMPLER_CLAMP_TO_BORDER ||
       a->address[1] == AIR_SAMPLER_CLAMP_TO_BORDER ||
       a->address[2] == AIR_SAMPLER_CLAMP_TO_BORDER) {
      float v = a->border_color == 2 ? 1.0f : 0.0f;
      st.border_color.f[0] = st.border_color.f[1] = st.border_color.f[2] = v;
      st.border_color.f[3] = a->border_color == 0 ? 0.0f : 1.0f;
   }
   return st;
}

/* The state for sampler slot `idx`: the shader's own if it declared one there,
 * and this harness's nearest/clamp-to-edge otherwise -- which is what the API
 * would have bound and what every measurement before inline samplers were
 * decoded was made with.
 */
static struct pipe_sampler_state
sampler_for_slot(const struct air_shader_info *info, unsigned idx, bool unnormalized,
                 bool compares, const struct air_sampler_state **from_shader)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->kind == AIR_RESOURCE_SAMPLER && r->inline_sampler && r->index == idx) {
         if (from_shader)
            *from_shader = &r->sampler;
         return sampler_from_air(&r->sampler, compares);
      }
   }
   if (from_shader)
      *from_shader = NULL;
   /* The API's sampler, and a comparison only if the shader asked for one.
    * MTLSamplerDescriptor's own compareFunction defaults to Never, so this is
    * the API's default sampler said completely rather than left out.
    */
   return (struct pipe_sampler_state){
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .unnormalized_coords = unnormalized,
      .compare_mode = compares ? PIPE_TEX_COMPARE_R_TO_TEXTURE
                               : PIPE_TEX_COMPARE_NONE,
      .compare_func = PIPE_FUNC_NEVER,
   };
}

/* 11-30: air.is_null_texture_* reads a word of bound slots (bit n = texture/image slot n)
 * from constant buffer info->null_query_ubo - 1 (air_intrinsics.c null_texture_query).
 * libredwoodair binds it per draw/dispatch (air_metal.c); air_run never did, so on the Mali
 * such a shader read through an unbound UBO descriptor -- address 0, an MMU read fault at
 * VA 0 and a job that never ends (MPSImage mps_stgf_* "HANG") -- while softpipe read 0,
 * "nothing bound". air_run binds every texture and image the shader declares, so all of
 * their bits are set. The word stays in static storage: Panfrost reads a user buffer at
 * draw time, not here. */
static void
bind_null_query_word(struct pipe_context *pipe, enum pipe_shader_type stage,
                     const struct air_shader_info *info)
{
   static uint32_t word[PIPE_SHADER_TYPES][4];

   if (!info->null_query_ubo)
      return;
   word[stage][0] = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if ((r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) && r->index < 32)
         word[stage][0] |= 1u << r->index;
   }
   pipe->set_constant_buffer(pipe, stage, info->null_query_ubo - 1, false,
                             &(struct pipe_constant_buffer){ .user_buffer = word[stage],
                                                             .buffer_size = sizeof(word[stage]) });
   printf("air_run: is_null_texture word 0x%x in constant buffer %u\n", word[stage][0],
          info->null_query_ubo - 1);
}

static int
dispatch_kernel(struct pipe_screen *screen, const struct air_shader_info *info,
                nir_shader *cs, const char *name, const char *how)
{
   /* Metal's threadgroup size is a dispatch argument, not a shader constant,
    * so the frontend leaves it variable (docs/dev/air.md section 7.4) and whoever
    * dispatches has to fix it. air_run is that whoever. It is not optional:
    * softpipe reads the block size from TGSI_PROPERTY_CS_FIXED_BLOCK_*, and
    * with a variable size those are zero, so it runs ZERO threads and the
    * output buffer comes back exactly as it went in. That looked like a
    * kernel that did nothing, and was only visible because the buffer was
    * filled with a distinctive pattern -- had it been zeroed, a kernel named
    * InitMinMax writing zeros would have been indistinguishable from this.
    */
   cs->info.workgroup_size[0] = block[0];
   cs->info.workgroup_size[1] = block[1];
   cs->info.workgroup_size[2] = block[2];
   cs->info.workgroup_size_variable = false;

   finalize_for_gallium(cs, screen);
   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   if (!pipe) {
      fprintf(stderr, "air_run: no context for a kernel\n");
      return 1;
   }
   printf("air_run: %s on %s (%s), as a compute kernel\n", name,
          screen->get_name(screen), how);

   /* every buffer the kernel declares; the device ones are what it writes */
   struct pipe_resource *bufs[32] = { 0 };
   /* The bytes this harness wrote, kept until the readback. The dump used to
    * recompute them from pattern_byte(), which --buffer N@OFF=HEX makes a lie:
    * a patched word looked changed by the kernel. Keeping the fill is also the
    * only way to say which words a kernel touched when it touches them past
    * the sixteen the dump prints -- and that is exactly what a prediction out
    * of tools/air/kinput.py has to be compared against.
    */
   uint8_t *before[32] = { 0 };
   unsigned sizes[32] = { 0 };
   bool writable[32] = { false };
   bool img_read[MAX_IMG] = { false }, img_write[MAX_IMG] = { false };
   unsigned num_img = 0;
   bool tex_used[MAX_IMG] = { false };
   unsigned num_tex = 0;
   unsigned num_ssbo = 0, num_written = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      unsigned bytes = r->size ? r->size : unsized_buffer_bytes();
      if (r->index >= ARRAY_SIZE(bufs))
         continue;
      uint8_t *bits = calloc(1, bytes);
      bool kept = false;
      unsigned from_file = fill_buffer(r->index, bits, bytes);
      if (from_file)
         printf("air_run: buffer at index %u, %u bytes, %u of them from "
                "AIR_RUN_BUFFER\n", r->index, bytes, from_file);

      if (r->kind == AIR_RESOURCE_CONSTANT_BUFFER) {
         /* A transform matrix filled with the byte pattern sends every sample
          * somewhere arbitrary, so what the shader computes says nothing about
          * what it is for. The identity is the one distinguished value a matrix
          * has, and the resource says it is one: air.arg_type_name is Apple's
          * own ("float4x4"), carried through from the module's metadata. Any
          * other constant buffer keeps the pattern -- this is the only place
          * the harness pretends to know what a buffer means, and it says so.
          */
         if (r->type_name && !strncmp(r->type_name, "float4x4", 8) && bytes >= 64) {
            float *m = (float *)bits;
            memset(m, 0, 64);
            m[0] = m[5] = m[10] = m[15] = 1.0f;
            printf("air_run: constant buffer %u is a %s, so it holds the identity and "
                   "not the fill\n", r->index, r->type_name);
         }
         struct pipe_resource *b = pipe_buffer_create(screen, PIPE_BIND_CONSTANT_BUFFER,
                                                      PIPE_USAGE_DEFAULT, bytes);
         pipe_buffer_write(pipe, b, 0, bytes, bits);
         pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, r->index, false,
                                   &(struct pipe_constant_buffer){
                                      .buffer = b, .buffer_size = bytes });
      } else if (r->kind == AIR_RESOURCE_DEVICE_BUFFER) {
         bufs[r->index] = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER,
                                             PIPE_USAGE_STAGING, bytes);
         pipe_buffer_write(pipe, bufs[r->index], 0, bytes, bits);
         sizes[r->index] = bytes;
         before[r->index] = bits;
         kept = true;
         writable[r->index] = r->write;
         num_ssbo = MAX2(num_ssbo, r->index + 1);
         num_written += r->write ? 1 : 0;
      } else if (r->kind == AIR_RESOURCE_IMAGE) {
         if (r->index >= MAX_IMG) {
            free(bits);
            fprintf(stderr, "air_run: %s binds an image at %u, past the %u this harness "
                            "keeps room for\n", name, r->index, MAX_IMG);
            return 1;
         }
         img_read[r->index] = r->read;
         img_write[r->index] = r->write;
         num_img = MAX2(num_img, r->index + 1);
      } else if (r->kind == AIR_RESOURCE_TEXTURE) {
         if (r->index >= MAX_IMG) {
            free(bits);
            fprintf(stderr, "air_run: %s binds a texture at %u, past the %u this harness "
                            "keeps room for\n", name, r->index, MAX_IMG);
            return 1;
         }
         tex_used[r->index] = true;
         num_tex = MAX2(num_tex, r->index + 1);
      }
      if (!kept)
         free(bits);
   }
   unsigned num_img_written = 0;
   for (unsigned i = 0; i < num_img; i++)
      num_img_written += img_write[i] ? 1 : 0;
   if (!num_written && !num_img_written) {
      fprintf(stderr, "air_run: %s writes no device buffer and no image, so a dispatch "
                      "would leave nothing to read back\n", name);
      return 1;
   }

   struct pipe_shader_buffer sb[32] = { 0 };
   unsigned mask = 0;
   for (unsigned i = 0; i < num_ssbo; i++) {
      sb[i].buffer = bufs[i];
      sb[i].buffer_size = sizes[i];
      if (writable[i])
         mask |= 1u << i;
   }
   pipe->set_shader_buffers(pipe, PIPE_SHADER_COMPUTE, 0, num_ssbo, sb, mask);

   /* The images, one resource each, with the format the kernel's own intrinsics
    * declare. A readable one is filled with the same texel pattern the draw
    * path uses -- texel (x,y,z) of slot n is (100+x+1000n, 200+y, 300+x+y+z,
    * 400) -- so that a kernel reading the wrong slot or the wrong texel cannot
    * come back with the right answer. A write-only one is left as the pattern
    * bytes so that a kernel which writes nothing is distinguishable from one
    * that writes zeros.
    */
   enum pipe_format ifmt[MAX_IMG];
   bool iisf[MAX_IMG];
   enum glsl_sampler_dim idim[MAX_IMG];
   bool iseen[MAX_IMG] = { false };
   unsigned nshape = 0;
   for (unsigned i = 0; i < MAX_IMG; i++) {
      ifmt[i] = PIPE_FORMAT_R32G32B32A32_FLOAT;
      iisf[i] = true;
      idim[i] = GLSL_SAMPLER_DIM_2D;
   }
   image_shapes(cs, ifmt, iisf, idim, iseen, &nshape);
   struct pipe_resource *imgs[MAX_IMG] = { 0 };
   struct pipe_image_view ivs[MAX_IMG] = { 0 };
   for (unsigned i = 0; i < num_img; i++) {
      unsigned depth = 1;
      imgs[i] = make_test_texture(screen, pipe, name, "an image", i, idim[i], img_is_array[i],
                                  ifmt[i], iisf[i],
                                  PIPE_BIND_SHADER_IMAGE | PIPE_BIND_SAMPLER_VIEW, &depth);
      if (!imgs[i])
         return 1;
      check_upload(pipe, imgs[i], depth, iisf[i], "image", i);
      ivs[i] = (struct pipe_image_view){
         .resource = imgs[i],
         .format = ifmt[i],
         .access = (img_read[i] ? PIPE_IMAGE_ACCESS_READ : 0) |
                   (img_write[i] ? PIPE_IMAGE_ACCESS_WRITE : 0),
         .shader_access = (img_read[i] ? PIPE_IMAGE_ACCESS_READ : 0) |
                          (img_write[i] ? PIPE_IMAGE_ACCESS_WRITE : 0),
         .u.tex.level = 0, .u.tex.first_layer = 0,
         .u.tex.last_layer = depth - 1,
      };
   }
   if (num_img)
      pipe->set_shader_images(pipe, PIPE_SHADER_COMPUTE, 0, num_img, 0, ivs);

   /* and the read-only textures, as sampler views with the same texel pattern */
   enum pipe_format tfmt[MAX_IMG];
   bool tisf[MAX_IMG];
   enum glsl_sampler_dim tdim[MAX_IMG];
   bool tseen[MAX_IMG] = { false };
   unsigned ntshape = 0;
   for (unsigned i = 0; i < MAX_IMG; i++) {
      tfmt[i] = PIPE_FORMAT_R32G32B32A32_FLOAT;
      tisf[i] = true;
      tdim[i] = GLSL_SAMPLER_DIM_2D;
   }
   texture_shapes(cs, tfmt, tisf, tdim, tseen, &ntshape);
   struct pipe_resource *texes[MAX_IMG] = { 0 };
   struct pipe_sampler_view *views[MAX_IMG] = { 0 };
   void *csampler = NULL;
   for (unsigned i = 0; i < num_tex; i++) {
      if (!tex_used[i])
         continue;
      unsigned depth = 1;
      texes[i] = make_test_texture(screen, pipe, name, "a texture", i, tdim[i], tex_is_array[i],
                                   tfmt[i], tisf[i], PIPE_BIND_SAMPLER_VIEW, &depth);
      if (!texes[i])
         return 1;
      check_upload(pipe, texes[i], depth, tisf[i], "texture", i);
      struct pipe_sampler_view vtempl = { 0 };
      u_sampler_view_default_template(&vtempl, texes[i], texes[i]->format);
      views[i] = pipe->create_sampler_view(pipe, texes[i], &vtempl);
   }
   if (num_tex) {
      /* one entry per texture, not the address of one pointer. bind_sampler_states
       * reads num_tex pointers from what it is given, so passing &csampler made
       * the driver take whatever followed that single variable on the stack and
       * store it as samplers[1..]; fd6_texture_state then dereferenced those for
       * ->seqno and died at a wild address. It only showed with two or more
       * textures, which is why 22 kernels bound images here without trouble and
       * four did not. The draw path below always did this correctly.
       *
       * One state per slot, and not one shared: a slot's sampler is whatever
       * that slot declares, and a shader may mix its own with the API's.
       */
      void *csamplers[MAX_IMG] = { 0 };
      bool compare_slot[MAX_IMG] = { 0 };
      compare_sampled_slots(cs, compare_slot, MAX_IMG);
      if (compare_without_a_function(info, compare_slot, MAX_IMG, name))
         return 1;
      for (unsigned i = 0; i < num_tex && i < MAX_IMG; i++) {
         const struct air_sampler_state *own = NULL;
         struct pipe_sampler_state st = sampler_for_slot(info, sp_sampler_slot(i), true,
                                                         compare_slot[i], &own);
         csamplers[i] = pipe->create_sampler_state(pipe, &st);
         csampler = csamplers[i];
         if (own)
            print_own_sampler(i, own, compare_slot[i]);
      }
      pipe->bind_sampler_states(pipe, PIPE_SHADER_COMPUTE, 0, num_tex, csamplers);
      pipe->set_sampler_views(pipe, PIPE_SHADER_COMPUTE, 0, num_tex, 0, false, views);
   }

   bind_null_query_word(pipe, PIPE_SHADER_COMPUTE, info);
   void *cso = pipe->create_compute_state(pipe, &(struct pipe_compute_state){
      .ir_type = PIPE_SHADER_IR_NIR, .prog = cs,
      .static_shared_mem = cs->info.shared_size });
   if (!cso) {
      fprintf(stderr, "air_run: the driver would not make a compute state of it\n");
      return 1;
   }
   pipe->bind_compute_state(pipe, cso);

   /* more than one thread, and the whole grid, so that a wrong index shows */
   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { block[0], block[1], block[2] },
      .grid = { grid_groups[0], grid_groups[1], grid_groups[2] },
   };
   /* A [[threadgroup(n)]] buffer argument is sized at dispatch (Metal's
    * setThreadgroupMemoryLength:atIndex:); the frontend places it after the shader's own
    * threadgroup arrays and the dispatcher asks for the space as variable_shared_mem. air_run
    * asked for none, so QuartzCore's APL kernels wrote their tg_mem through a zero-sized
    * workgroup-memory window and the Mali took a write fault at 0x80 (11-29, also with --zero).
    * AIR_RUN_TGMEM=N sets the bytes (default 16384; the Mali-G71 allows 32 KB). */
   /* 12-01: several threadgroup buffers ([[threadgroup(0..7)]], nir_air.h tg_buffers):
    * AIR_RUN_TGMEM=N[,N1,...] per index (default: 16384 shared evenly, 16-aligned); the
    * bases of 1..7 go into the tg_base_ubo word as the Metal runtime does */
   static uint32_t tg_base[8];
   for (unsigned i = 0; i < info->num_resources; i++) {
      if (info->resources[i].kind != AIR_RESOURCE_THREADGROUP_BUFFER)
         continue;
      const char *e = getenv("AIR_RUN_TGMEM");
      uint32_t used = info->tg_buffers ? info->tg_buffers : 1;
      unsigned n = util_bitcount(used), total = 0, lens[8] = { 0 };
      const char *p = e;
      for (unsigned k = 0; k < 8; k++) {
         if (!(used & (1u << k)))
            continue;
         unsigned v = ALIGN_POT(16384u / n, 16);
         if (p && *p) {
            v = (unsigned)strtoul(p, (char **)&p, 0);
            if (*p == ',')
               p++;
         }
         lens[k] = v;
         tg_base[k] = info->threadgroup_bytes + total;
         total += ALIGN_POT(v, 16);
      }
      grid.variable_shared_mem = total <= 32768u ? total : 32768u;
      printf("air_run: %u bytes of threadgroup memory for %u threadgroup buffer argument%s%s\n",
             grid.variable_shared_mem, n, n == 1 ? "" : "s", e ? " (AIR_RUN_TGMEM)" : "");
      if (info->tg_base_ubo) {
         struct pipe_constant_buffer word = { .user_buffer = tg_base, .buffer_size = sizeof(tg_base) };
         pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, info->tg_base_ubo - 1, false, &word);
         for (unsigned k = 1; k < 8; k++)
            if (used & (1u << k))
               printf("air_run: threadgroup buffer %u: %u bytes at %u (constant buffer %u)\n", k,
                      lens[k], tg_base[k], info->tg_base_ubo - 1);
      }
      break;
   }
   if (grid_groups[0] * grid_groups[1] * grid_groups[2] > 1)
      printf("air_run: %ux%ux%u threadgroups (--grid)\n", grid_groups[0], grid_groups[1], grid_groups[2]);
   printf("air_run: dispatching %ux%ux%u threads in one workgroup; %u device buffer%s bound, "
          "%u of them written, filled with %s\n",
          block[0], block[1], block[2], num_ssbo, num_ssbo == 1 ? "" : "s", num_written,
          zero_fill ? "ZEROS (--zero: a degenerate input, see docs/dev/air.md section 5)"
                    : ones_fill ? "0xff BYTES (--ones: a degenerate input)"
                    : library_fill ? "the floats ((w * 13) % 29 - 14) / 4"
                                   : "(i * 7 + 13) & 0xff");
   if (num_img || num_tex)
      printf("air_run: %u image%s bound (%u written) and %u texture%s, %ux%u, texel (x,y,z) of "
             "slot n = (100+x+1000n, 200+y, 300+x+y+z, 400)\n", num_img,
             num_img == 1 ? "" : "s", num_img_written, num_tex, num_tex == 1 ? "" : "s",
             TEX_SIZE, TEX_SIZE);
   pipe->launch_grid(pipe, &grid);
   bool finished = finish_or_say_why(screen, pipe, "dispatch");

   for (unsigned i = 0; i < num_ssbo; i++) {
      if (!writable[i])
         continue;
      struct pipe_transfer *xfer;
      uint32_t *p = pipe_buffer_map(pipe, bufs[i], PIPE_MAP_READ, &xfer);
      if (!p) {
         fprintf(stderr, "air_run: device buffer %u could not be read back\n", i);
         return 1;
      }
      unsigned words = MIN2(sizes[i] / 4, block[0] * block[1] * block[2]);
      printf("air_run: device buffer %u after the dispatch, first %u words:\n", i, words);
      for (unsigned w = 0; w < words; w++)
         printf("  [%2u] %11u  0x%08x\n", w, p[w], p[w]);

      /* A buffer the shader writes that comes back bit-identical to the fill
       * is not a result, and the only thing worse than no number is a number
       * that looks like one.
       *
       * This is not hypothetical and not rare. On the phone, a boot survives
       * about two dozen dispatches that bind textures or images; after that
       * every dispatch still "succeeds", every readback still prints, and
       * nothing the GPU writes is ever visible again -- measured on
       * 20 October (logs/182513-run.log: writes land for the 13th, 15th and
       * 23rd kernel of the run and for nothing after it, while the same
       * kernels and four probe kernels all write correctly in a short run,
       * logs/182805-run.log). The same boot later refuses an allocation
       * outright with "bo_allocate: alloc failed". So the words below can be
       * a statement about how long the run had been going rather than about
       * the shader, and whoever reads them has to be told which.
       */
      /* and then every word of the whole buffer that differs from what went in,
       * capped so that a kernel which rewrites all 1024 of them does not push
       * the rest of a run out of the boot log (the loader keeps the first
       * 256 KB and the last 1 MB and drops the middle).
       */
      unsigned changed = 0, shown = 0;
      const uint32_t *was = (const uint32_t *)before[i];
      for (unsigned w = 0; was && w < sizes[i] / 4; w++) {
         if (p[w] == was[w])
            continue;
         changed++;
         if (shown < 24) {
            printf("  changed [%4u] 0x%08x -> 0x%08x\n", w, was[w], p[w]);
            shown++;
         }
      }
      if (was && changed)
         printf("air_run: device buffer %u: %u of its %u words differ from what this "
                "harness wrote%s\n", i, changed, sizes[i] / 4,
                shown < changed ? " (the first 24 are above)" : "");
      else if (was)
         printf("air_run: device buffer %u came back bit-identical to the fill, so this "
                "dispatch wrote nothing visible. Either the shader writes elsewhere, or "
                "the GPU has stopped making writes visible -- which it does after a few "
                "dozen dispatches in one boot (docs/dev/air.md section 4).\n", i);
      pipe_buffer_unmap(pipe, xfer);
   }

   if (!finished) {
      fprintf(stderr, "air_run: %s: the dispatch did not finish, so no number here is "
                      "evidence\n", name);
      return 1;
   }

   /* and every image the kernel wrote: without this a dispatch that writes only
    * an image -- which is most of the corpus's kernels -- would have nothing to
    * read back, and air_run would have reported a successful run of something
    * it had not looked at.
    */
   for (unsigned i = 0; i < num_img; i++) {
      if (!img_write[i])
         continue;
      struct pipe_transfer *xfer;
      unsigned depth = idim[i] == GLSL_SAMPLER_DIM_3D ? TEX_SIZE : 1;
      void *pix = pipe->texture_map(pipe, imgs[i], 0, PIPE_MAP_READ,
                                    &(struct pipe_box){ .width = TEX_SIZE,
                                                        /* a 1D image is one row (11-29) */
                                                        .height = imgs[i]->height0,
                                                        .depth = depth }, &xfer);
      if (!pix) {
         fprintf(stderr, "air_run: image %u could not be read back\n", i);
         return 1;
      }
      bool one_row = imgs[i]->height0 == 1;
      printf("air_run: image %u after the dispatch, texels (0,0) and (1,%u):\n", i, one_row ? 0 : 1);
      for (unsigned t = 0; t < 2; t++) {
         unsigned x = t, y = one_row ? 0 : t;
         for (unsigned c = 0; c < 4; c++) {
            unsigned k = (y * (xfer->stride / (4 * sizeof(float))) + x) * 4 + c;
            if (iisf[i])
               printf("  (%u,%u)[%u] %.9g\n", x, y, c, (double)((float *)pix)[k]);
            else
               printf("  (%u,%u)[%u] %11d\n", x, y, c, ((int32_t *)pix)[k]);
         }
      }
      pipe->texture_unmap(pipe, xfer);
   }

   pipe->destroy(pipe);
   screen->destroy(screen);
   return 0;
}

#ifdef GALLIUM_PANFROST
/* The Mali (Darwin on redwood): a faulted job still completes its fence, so "the dispatch finished"
 * does not say the GPU did the work. The kernel counts faults; the difference over this run does. */
static uint64_t faults_before[4];
static bool faults_known;

static void
say_faults(void)
{
   uint64_t after[4];

   if (faults_known && redwood_drm_counts(after) == 0)
      printf("air_run: GPU faults during this run: %llu (resets %llu, jobs %llu)\n",
             (unsigned long long)(after[1] - faults_before[1]),
             (unsigned long long)(after[2] - faults_before[2]),
             (unsigned long long)(after[0] - faults_before[0]));
}
#endif

/* AIR_RUN_FC=INDEX=VALUE[,...] applied to the pipeline's function constants (12-01: a
 * function of its own, run after the linked modules' constants are merged in) */
static void
apply_fc_env(struct air_constant_value *fc, unsigned num_fc)
   {
   const char *e = getenv("AIR_RUN_FC");
   while (e && *e) {
      unsigned idx;
      unsigned long long val;
      int used = 0;
      if (sscanf(e, "%u=%lli%n", &idx, &val, &used) != 2 || used <= 0)
         break;
      /* 11-29: INDEX=W0:W1[:W2:W3] gives a wide constant its further 64-bit words */
      unsigned long long more[3] = { 0 };
      for (unsigned m = 0; m < 3 && e[used] == ':'; m++) {
         int u2 = 0;
         if (sscanf(e + used + 1, "%lli%n", &more[m], &u2) != 1 || u2 <= 0)
            break;
         used += 1 + u2;
      }
      bool found = false;
      for (unsigned k = 0; k < num_fc; k++)
         if (fc[k].index == idx) {
            fc[k].bits = (uint64_t)val;
            for (unsigned m = 0; m < 3; m++)
               fc[k].more[m] = more[m];
            fc[k].undefined = false;
            found = true;
            printf("air_run: function constant %u (%s) = %llu (AIR_RUN_FC)\n", idx,
                   fc[k].name ? fc[k].name : "?", val);
         }
      if (!found)
         printf("air_run: AIR_RUN_FC: this shader has no function constant %u\n", idx);
      e += used;
      if (*e == ',')
         e++;
   }
}

int
main(int argc, char **argv)
{
   sp_reset_sampler_map();
   /* --disasm: ask ir3 to print the Adreno instructions it generates. The
    * screen's name proves fd_screen_create won; it does not prove that the
    * shader itself went through ir3 rather than some later software path, and
    * the four floats look identical either way. ir3's own disassembly in the
    * log is the positive proof. IR3_SHADER_DEBUG is read once, at compiler
    * creation, so it has to be set before the screen is made.
    */
   bool want_disasm = false;
   /* --library runs an air.visible library function through the generated
    * wrapper (nir_air.h): there is nothing to dispatch otherwise, so these 135
    * modules were never run at all.
    */
   bool want_library = false;
   /* --buffer FILE is AIR_RUN_BUFFER as an argument, and it exists because the
    * device has no shell to set one with. iOS 16.5's own root carries no sh at
    * all -- /bin holds df and ps -- and the job list that runs this is read by
    * our init, which splits a line on blanks and has no notion of a variable
    * (userland/src/init.c, run_command). So a generated suite whose every
    * module reads its own bytes could not be run on the phone until this
    * option existed: with it each module is one ordinary job line.
    */
   while (argc > 1 && argv[1][0] == '-') {
      if (!strcmp(argv[1], "--disasm")) {
         want_disasm = true;
         setenv("IR3_SHADER_DEBUG", "disasm", 1);
         argv++;
         argc--;
      } else if (!strcmp(argv[1], "--zero")) {
         zero_fill = true;
         argv++;
         argc--;
      } else if (!strcmp(argv[1], "--ones")) {
         ones_fill = true;
         argv++;
         argc--;
      } else if (!strcmp(argv[1], "--library")) {
         want_library = library_fill = true;
         argv++;
         argc--;
      } else if (!strcmp(argv[1], "--selftest") && argc > 2) {
         selftest = argv[2];
         argv += 2;
         argc -= 2;
      } else if (!strcmp(argv[1], "--link") && argc > 2) {
         /* 11-29: --link LIB.metallib:FUNCTION[=NAME]: FUNCTION of LIB is linked as the
          * visible function NAME (default FUNCTION), which the shader calls as
          * NAME.MTL_VISIBLE_FN_REF -- Metal's linkedFunctions / a stitched function */
         if (num_links < ARRAY_SIZE(links))
            links[num_links++] = argv[2];
         argv += 2;
         argc -= 2;
      } else if (!strcmp(argv[1], "--grid") && argc > 2) {
         unsigned x = 0, y = 0, z = 0;
         if (sscanf(argv[2], "%u,%u,%u", &x, &y, &z) != 3 || !x || !y || !z) {
            fprintf(stderr, "air_run: --grid wants X,Y,Z and all three above zero\n");
            return 2;
         }
         grid_groups[0] = x, grid_groups[1] = y, grid_groups[2] = z;
         argv += 2;
         argc -= 2;
      } else if (!strcmp(argv[1], "--block") && argc > 2) {
         unsigned x = 0, y = 0, z = 0;

         if (sscanf(argv[2], "%u,%u,%u", &x, &y, &z) != 3 || !x || !y || !z) {
            fprintf(stderr, "air_run: --block wants X,Y,Z and all three above zero\n");
            return 2;
         }
         block[0] = x, block[1] = y, block[2] = z;
         argv += 2;
         argc -= 2;
      } else if (!strcmp(argv[1], "--buffer") && argc > 2) {
         if (!add_buffer_patch(argv[2]))
            setenv("AIR_RUN_BUFFER", argv[2], 1);
         argv += 2;
         argc -= 2;
      } else {
         break;
      }
   }
   if (argc < 2) {
      fprintf(stderr, "usage: air_run [--disasm] [--library] [--block X,Y,Z] "
                      "[--buffer FILE | --buffer N@OFF=HEX] "
                      "[--zero | --ones] FILE[.metallib] [FUNCTION]\n");
      return 2;
   }

   watch_for_faults();
   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);

   /* the module */
   FILE *f = fopen(argv[1], "rb");
   if (!f) {
      perror(argv[1]);
      return 1;
   }
   fseek(f, 0, SEEK_END);
   size_t size = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *data = ralloc_size(ctx, size);
   if (fread(data, 1, size, f) != size) {
      fprintf(stderr, "air_run: short read of %s\n", argv[1]);
      return 1;
   }
   fclose(f);

   const void *bitcode = data;
   size_t bitcode_size = size;
   const char *want = argc > 2 ? argv[2] : NULL;
   const char *name = argv[1];
   if (size >= 4 && !memcmp(data, "MTLB", 4)) {
      struct air_metallib lib;
      const char *err;
      if (!air_metallib_parse(ctx, data, size, &lib, &err)) {
         fprintf(stderr, "air_run: %s: %s\n", argv[1], err);
         return 1;
      }
      unsigned pick = lib.num_functions;
      for (unsigned i = 0; i < lib.num_functions; i++) {
         if (!want || !strcmp(want, lib.functions[i].name)) {
            pick = i;
            break;
         }
      }
      if (pick == lib.num_functions) {
         fprintf(stderr, "air_run: no function %s\n", want ? want : "(any)");
         return 1;
      }
      bitcode = lib.functions[pick].bitcode;
      bitcode_size = lib.functions[pick].bitcode_size;
      name = lib.functions[pick].name;
   }

   /* The screen: the GPU's where the kernel has one to drive, softpipe
    * otherwise. The same source therefore runs on this machine (no msm
    * device, so it falls back and draws in software) and on the phone, where
    * it opens the Adreno exactly as the port's own Mesa does
    * (osmesa_create_gpu_screen in tools/mesa/freedreno-darwin.patch).
    * AIR_RUN_SOFTWARE=1 forces software even where a GPU is present.
    */
   struct pipe_screen *screen = NULL;
   const char *how = "software";
#ifdef GALLIUM_FREEDRENO
   if (!debug_get_bool_option("AIR_RUN_SOFTWARE", false)) {
      int fd = drmOpenWithType("msm", NULL, DRM_NODE_RENDER);
      if (fd >= 0) {
         /* The driver option cache has to be real, not a zeroed struct:
          * fd_screen_create passes it straight to driParseConfigFiles, which
          * dereferences it. A zeroed one died at address 0x10 on the phone --
          * the first thing this program ever did on a machine that has a GPU,
          * and invisible on any machine that has not. This is the sequence
          * osmesa_create_gpu_screen() uses in tools/mesa/freedreno-darwin.patch,
          * which is the one CoreAnimation goes through on this device daily.
          */
         static const driOptionDescription freedreno_options[] = {
#include "freedreno/driinfo_freedreno.h"
         };
         static driOptionCache info, cache;
         static struct pipe_screen_config config;

         driParseOptionInfo(&info, freedreno_options, ARRAY_SIZE(freedreno_options));
         driParseConfigFiles(&cache, &info, 0, "msm", NULL, NULL, NULL, 0, NULL, 0);
         config.options = &cache;
         config.options_info = &info;

         screen = fd_drm_screen_create_renderonly(fd, NULL, &config);
         if (screen)
            how = "the GPU, through the kernel's msm device";
         else
            fprintf(stderr, "air_run: the msm device opened but gave no screen\n");
      }
   }
#elif defined(GALLIUM_PANFROST)
   if (!debug_get_bool_option("AIR_RUN_SOFTWARE", false)) {
      /* the Exynos 990 phone's Mali-G77: as air_metal.c's rwa_device_open */
      int fd = drmOpenWithType("panfrost", NULL, DRM_NODE_RENDER);
      if (fd >= 0) {
         static const driOptionDescription panfrost_options[] = {
#include "panfrost/driinfo_panfrost.h"
         };
         static driOptionCache info, cache;
         static struct pipe_screen_config config;

         driParseOptionInfo(&info, panfrost_options, ARRAY_SIZE(panfrost_options));
         driParseConfigFiles(&cache, &info, 0, "panfrost", NULL, NULL, NULL, 0, NULL, 0);
         config.options = &cache;
         config.options_info = &info;

         screen = panfrost_drm_screen_create(fd, &config);
         if (screen && redwood_drm_counts(faults_before) == 0) {
            faults_known = true;
            atexit(say_faults);
         }
         if (screen)
            how = "the GPU, through the kernel's panfrost device";
         else
            fprintf(stderr, "air_run: the panfrost device opened but gave no screen\n");
      }
   }
#endif
   if (!screen)
      screen = sw_screen_create(null_sw_create());
   if (!screen) {
      fprintf(stderr, "air_run: no gallium screen\n");
      return 1;
   }
   printf("air_run: %s on %s (%s)\n", name, screen->get_name(screen), how);
   if (selftest)
      return run_selftest(screen);

   const void *options =
      screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_FRAGMENT);
   if (!options) {
      fprintf(stderr, "air_run: this screen takes no NIR\n");
      return 1;
   }

   /* the shader */
   struct air_constant_value *fc;
   unsigned num_fc = air_module_function_constants(ctx, bitcode, bitcode_size, &fc);
   /* AIR_RUN_FC=INDEX=VALUE[,INDEX=VALUE...]: the values a Metal pipeline would give its
    * function constants (default 0 for each). 11-29: AV1SW BlitLumaKernel_Uint shifts its
    * texel by kBitDepth == 8 ? 0 : 16 - kBitDepth (function constant 1), so with the default
    * 0 it shifts by 16 and a 16-bit result is 0 -- the zeros the Mali-G71 wrote were right. */
   /* A kernel's [[stage_in]] needs the pipeline's stage-input descriptor, which
    * Metal gives at pipeline creation and air_run has no API for. This one is
    * representative, for measuring that such kernels compile: attribute n is read
    * from buffer 16 + n (above the kernel's own buffers in the corpus), offset 0,
    * stride 16, one element per thread_position_in_grid.x.
    * AIR_RUN_STAGE_IN=FORMAT[:STEP[:INDEXTYPE]] changes the MTLAttributeFormat
    * (default 31, Float4), the MTLStepFunction (default 5) and the MTLIndexType of
    * an ...Indexed step (index buffer 15). Nothing is bound there: the dispatch
    * itself is only meaningful with AIR_RUN_COMPILE_ONLY. */
   static struct air_stage_in stage_in;
   {
      unsigned sfmt = 31, sstep = 5, sidx = 1;
      const char *e = getenv("AIR_RUN_STAGE_IN");
      if (e)
         sscanf(e, "%u:%u:%u", &sfmt, &sstep, &sidx);
      for (unsigned n = 0; n + 16 < AIR_MAX_STAGE_IN; n++) {
         stage_in.attribute[n].format = sfmt;
         stage_in.attribute[n].buffer_index = 16 + n;
         stage_in.layout[16 + n].stride = 16;
         stage_in.layout[16 + n].step_function = sstep;
      }
      stage_in.index_type = sidx;
      stage_in.index_buffer_index = 15;
   }
   struct air_linked_function linked[ARRAY_SIZE(links)];
   unsigned num_linked = 0;
   for (unsigned l = 0; l < num_links; l++) {
      char *spec = ralloc_strdup(ctx, links[l]);
      char *colon = strrchr(spec, ':');
      if (!colon) {
         fprintf(stderr, "air_run: --link %s: want LIB:FUNCTION[=NAME]\n", links[l]);
         return 2;
      }
      *colon = 0;
      char *fname = colon + 1, *alias = strchr(fname, '=');
      if (alias)
         *alias++ = 0;
      FILE *lf = fopen(spec, "rb");
      if (!lf) {
         perror(spec);
         return 1;
      }
      fseek(lf, 0, SEEK_END);
      long lsize = ftell(lf);
      fseek(lf, 0, SEEK_SET);
      void *ldata = ralloc_size(ctx, lsize);
      if (fread(ldata, 1, lsize, lf) != (size_t)lsize) {
         fclose(lf);
         fprintf(stderr, "air_run: short read of %s\n", spec);
         return 1;
      }
      fclose(lf);
      if (lsize < 4 || memcmp(ldata, "MTLB", 4)) {
         /* a bare bitcode module (a test function written as LLVM IR) */
         linked[num_linked++] = (struct air_linked_function) {
            .name = alias ? alias : fname, .function = fname, .bitcode = ldata, .size = lsize,
         };
         fprintf(stderr, "air_run: linked %s (bitcode) as %s\n", fname, alias ? alias : fname);
         continue;
      }
      struct air_metallib llib;
      const char *lerr;
      if (!air_metallib_parse(ctx, ldata, lsize, &llib, &lerr)) {
         fprintf(stderr, "air_run: %s: %s\n", spec, lerr);
         return 1;
      }
      unsigned k;
      for (k = 0; k < llib.num_functions && strcmp(llib.functions[k].name, fname); k++)
         ;
      if (k == llib.num_functions) {
         fprintf(stderr, "air_run: --link: no function %s in %s\n", fname, spec);
         return 1;
      }
      linked[num_linked++] = (struct air_linked_function) {
         .name = alias ? alias : fname, .function = fname,
         .bitcode = llib.functions[k].bitcode, .size = llib.functions[k].bitcode_size,
      };
      fprintf(stderr, "air_run: linked %s as %s\n", fname, alias ? alias : fname);
   }
   /* 12-01: Metal's function constants belong to the pipeline: a linked function
    * (MPSCore's read_f, setupCoordSizeSrc0, ...) reads the same ones by index, so
    * each linked module's constants join the list (first one per index wins) */
   for (unsigned l = 0; l < num_linked; l++) {
      struct air_constant_value *lfc;
      unsigned nl = air_module_function_constants(ctx, linked[l].bitcode, linked[l].size, &lfc);
      for (unsigned j = 0; j < nl; j++) {
         bool have = false;
         for (unsigned k = 0; k < num_fc; k++)
            have |= fc[k].index == lfc[j].index;
         if (have)
            continue;
         fc = reralloc(ctx, fc, struct air_constant_value, num_fc + 1);
         fc[num_fc++] = lfc[j];
      }
   }
   apply_fc_env(fc, num_fc);
   struct air_to_nir_options air_options = { .constants = fc, .num_constants = num_fc,
                                            .library_wrapper = want_library,
                                            .stage_in = &stage_in,
                                            .linked = linked, .num_linked = num_linked };
   struct air_shader_info info;
   const char *err;
   nir_shader *fs = air_to_nir(ctx, bitcode, bitcode_size, NULL, &air_options, options,
                               &info, &err);
   if (!fs) {
      fprintf(stderr, "air_run: %s: %s\n", name, err);
      return 1;
   }
   if (info.stage == MESA_SHADER_COMPUTE)
      return dispatch_kernel(screen, &info, fs, name, how);
   if (info.stage != MESA_SHADER_FRAGMENT) {
      fprintf(stderr, "air_run: %s is a %s shader; only fragment shaders are drawn here\n",
              name, gl_shader_stage_name(info.stage));
      return 1;
   }
   /* The render target's format follows the shader's own output type. A Metal
    * fragment shader returning uint4 writes integers, and reading those back
    * through a float target gives the right bits read the wrong way -- which
    * looks exactly like a translation bug and is not one.
    */
   enum pipe_format rt_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
   bool rt_is_float = true;
   bool rt_is_half = false;
   /* Which attachment to read back: the lowest one the shader writes, not
    * target 0. clearFragment04 writes FRAG_RESULT_DATA1 alone, and target 0
    * then holds the clear colour -- a correct result that looks exactly like
    * a shader which stored nothing.
    */
   unsigned read_rt = ~0u;
   /* 11-29: the components the shader's output HAS. A `float` return
    * (scn_hdr_luminance_frag) leaves G, B and A of the RGBA target undefined:
    * the Mali-G71 replicated R, softpipe left whatever was there, and the
    * comparison reported a DIFF about nothing. Only these are printed. */
   unsigned rt_comps = 4;
   nir_foreach_variable_with_modes(var, fs, nir_var_shader_out) {
      if (var->data.location < FRAG_RESULT_DATA0)
         continue;
      unsigned idx = var->data.location - FRAG_RESULT_DATA0;
      if (idx >= read_rt)
         continue;
      read_rt = idx;
      rt_comps = MAX2(glsl_get_vector_elements(glsl_without_array(var->type)), 1);
      enum glsl_base_type base = glsl_get_base_type(glsl_without_array(var->type));
      if (base != GLSL_TYPE_FLOAT && base != GLSL_TYPE_FLOAT16 &&
          base != GLSL_TYPE_DOUBLE) {
         /* unsigned, not signed: an LLVM integer carries no signedness, so
          * both this and tools/air/cpuref.py print the bits unsigned and the
          * two can be compared
          */
         rt_format = PIPE_FORMAT_R32G32B32A32_UINT;
         rt_is_float = false;
      } else if (base == GLSL_TYPE_FLOAT16) {
         /* A half return needs a half target. Through a 32-bit one the half is
          * widened the moment it is written, and NIR then folds the conversion
          * that produced it into a 32-bit one: the generated Adreno code for
          * air.convert.f.f16.u.i32 was four cov.u32f32 and not one cov.u32f16,
          * so the shader computed f32(x) while the reference computed f16(x)
          * and the comparison meant nothing. Ten declarations of the corpus
          * return half and every one of them was being reported as agreeing on
          * the strength of a case that was never compared (docs/dev/air.md,
          * section 4 item 4).
          *
          * The chain is still u32 -> f32 -> f16 rather than a single
          * conversion wherever NIR widens before the store, so a value needing
          * to round at both steps can differ from one direct conversion by
          * double rounding. None of the pool's values does, but a future one
          * might, and that is a property of the harness and not of the GPU.
          */
         /* As of now nothing reaches this branch: tools/air/intrincheck.py packs
          * every float-ish result into a float4, so no generated shader declares
          * a half output. It is here because the target was one of the two things
          * missing and is the half that belongs on this side; the other half needs
          * a half render target in the generator, whose air.arg_type_name the
          * corpus does not attest (docs/dev/air.md, section 4 item 4).
          */
         rt_format = PIPE_FORMAT_R16G16B16A16_FLOAT;
         rt_is_float = true;
         rt_is_half = true;
      } else {
         rt_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
         rt_is_float = true;
      }
   }
   if (read_rt == ~0u) {
      fprintf(stderr, "air_run: %s writes no colour attachment\n", name);
      return 1;
   }

   /* A shader may declare a render target and never store to it:
    * texturedFragment3DDepth returns {undef, depth} and its only real output
    * is FRAG_RESULT_DEPTH. Reading the colour then gives the clear value,
    * which is a number that means nothing -- worse than no number, because it
    * looks like a result. This harness binds no depth attachment, so say so.
    */
   bool stores_colour = false;
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
            if (d && d->deref_type == nir_deref_type_var &&
                d->var->data.location == (int)(FRAG_RESULT_DATA0 + read_rt))
               stores_colour = true;
         }
      }
   }
   if (!stores_colour) {
      fprintf(stderr, "air_run: %s stores nothing to a colour attachment -- its output is "
                      "depth or stencil, which this harness does not read back\n", name);
      return 1;
   }

   /* A shader that discards cannot be run by this screen, and that is
    * softpipe's limit rather than the frontend's. air.discard_fragment becomes
    * NIR's `demote` (air_intrinsics.c says at length why it is demote and not
    * terminate); nir_to_tgsi sends it to TGSI_OPCODE_DEMOTE, which the
    * interpreter does not implement -- tgsi_exec.c has a case for KILL and
    * none for DEMOTE, so exec_instruction falls through to its `assert(0)` and
    * the whole run aborts at tgsi_exec.c:5943. An abort inside a check reads
    * like a crash in the thing being checked, so it is refused here by name,
    * the way the multisample textures below are.
    *
    * ir3 has both instructions and compiles these, so what is open is the
    * VALUE a discarding shader leaves in the framebuffer, and that is a
    * question for the phone.
    */
   /* 11-29: softpipe only. The Mali-G71's Bifrost has DISCARD and panfrost compiles demote
    * (0106); refusing it there kept SpriteKit's discarding fragments off the GPU. */
   bool software_screen = !strcmp(how, "software");
   if (fs->info.fs.uses_discard && software_screen) {
      fprintf(stderr, "air_run: %s discards fragments, and this screen's TGSI "
                      "interpreter has no DEMOTE case at all (tgsi_exec.c), so it is "
                      "not run rather than run against the wrong thing\n", name);
      return 1;
   }

   /* And the rest of the family this interpreter does not have.
    *
    * `grep -c TGSI_OPCODE_VOTE_ALL tgsi_exec.c` is 0, and so are BALLOT,
    * READ_FIRST, READ_INVOC, READ_HELPER and DEMOTE: nir_to_tgsi emits all of
    * them and softpipe's exec_instruction implements none, so it falls through
    * to its own assert(0) -- an abort in the middle of a check, which reads
    * like a crash in the thing being checked rather than like a screen that
    * cannot do this. The quad swaps are worse again: nir_to_tgsi has no case
    * for them either, prints "Unknown intrinsic" and then asserts inside
    * ureg_swizzle on the register it never made.
    *
    * So a shader that asks for a cross-lane value is refused here by name. It
    * is not a frontend limit and not a hardware one -- ir3 has real
    * instructions for every one of these, and compiles them -- which is why
    * the refusal names the screen.
    */
   const char *no_lanes = NULL;
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
            switch (op) {
            case nir_intrinsic_vote_all:
            case nir_intrinsic_vote_any:
            case nir_intrinsic_vote_feq:
            case nir_intrinsic_vote_ieq:
            case nir_intrinsic_ballot:
            case nir_intrinsic_read_first_invocation:
            case nir_intrinsic_read_invocation:
            case nir_intrinsic_reduce:
            case nir_intrinsic_inclusive_scan:
            case nir_intrinsic_exclusive_scan:
            case nir_intrinsic_shuffle:
            case nir_intrinsic_shuffle_xor:
            case nir_intrinsic_shuffle_up:
            case nir_intrinsic_shuffle_down:
            case nir_intrinsic_quad_broadcast:
            case nir_intrinsic_quad_swap_horizontal:
            case nir_intrinsic_quad_swap_vertical:
            case nir_intrinsic_quad_swap_diagonal:
            case nir_intrinsic_is_helper_invocation:
               no_lanes = nir_intrinsic_infos[op].name;
               break;
            default:
               break;
            }
            if (no_lanes)
               break;
         }
         if (no_lanes)
            break;
      }
      if (no_lanes)
         break;
   }
   if (no_lanes && software_screen) {
      fprintf(stderr, "air_run: %s reads another lane (NIR's %s), and this screen's "
                      "TGSI interpreter implements none of the subgroup or quad "
                      "opcodes nir_to_tgsi emits for them, so it is not run rather "
                      "than aborting inside softpipe\n", name, no_lanes);
      return 1;
   }

   /* As libredwoodair's retype_integer_outputs (air_metal.c): Metal writes an integer output's
    * BITS into an integer attachment, the Mali's blend unit converts from the output's type
    * and saturates, so an int4 >= 2^31 into RGBA32UI came back 0 (11-29 AppleMetalGLRenderer
    * batch: clearFragment02 vs 03, the same code, only the values' top bit differs). Integer
    * outputs take the attachment's signedness here too. */
   nir_foreach_shader_out_variable(var, fs) {
      if (var->data.location < FRAG_RESULT_DATA0 || !glsl_type_is_vector_or_scalar(var->type))
         continue;
      enum glsl_base_type ob = glsl_get_base_type(var->type);
      if (util_format_is_pure_uint(rt_format) && ob == GLSL_TYPE_INT)
         var->type = glsl_vector_type(GLSL_TYPE_UINT, glsl_get_vector_elements(var->type));
      else if (util_format_is_pure_sint(rt_format) && ob == GLSL_TYPE_UINT)
         var->type = glsl_vector_type(GLSL_TYPE_INT, glsl_get_vector_elements(var->type));
   }
   nir_fixup_deref_types(fs);   /* the derefs of a retyped output carry the old type (NIR validation) */
   finalize_for_gallium(fs, screen);

   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);

   /* One target per render target the shader writes: a shader whose outputs
    * outnumber the framebuffer's attachments draws nothing at all, which
    * looks like a translation that produced no stores.
    */
   unsigned num_rt = MAX2(info.num_render_targets, read_rt + 1);
   if (num_rt > PIPE_MAX_COLOR_BUFS) {
      fprintf(stderr, "air_run: %u render targets, more than this can bind\n", num_rt);
      return 1;
   }
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = rt_format,
      .width0 = WIDTH,
      .height0 = HEIGHT,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_resource *target = NULL;
   /* 11-29: samples = 1, blend colour and stencil reference set, as libredwoodair draws: on the
    * Mali every air_run draw covered only pixel (0,0) (AIR_RUN_ALL_PIXELS), a8mtl's all 16.
    * AIR_RUN_FB_SAMPLES0=1 gives the old samples = 0. */
   struct pipe_framebuffer_state fb = {
      .width = WIDTH, .height = HEIGHT, .nr_cbufs = num_rt,
      .samples = getenv("AIR_RUN_FB_SAMPLES0") ? 0 : 1,
   };
   for (unsigned i = 0; i < num_rt; i++) {
      struct pipe_resource *res = screen->resource_create(screen, &templ);
      fb.cbufs[i] = pipe->create_surface(pipe, res,
         &(struct pipe_surface){ .format = templ.format });
      if (i == read_rt)
         target = res;
   }
   pipe->set_framebuffer_state(pipe, &fb);

   pipe->set_viewport_states(pipe, 0, 1, &(struct pipe_viewport_state){
      /* The y scale is NEGATIVE, and that is Metal's rule rather than a convention picked
       * here. Metal's render-target origin is the top left and its NDC y points up, so clip
       * y = +1 belongs in memory row 0; a positive y scale puts clip y = -1 there, which is
       * OpenGL's drawable rule and what this code did until now (docs/metal.md 10.28). Mesa
       * negates y in exactly this place, for exactly this reason, when it draws to a window.
       *
       * It is landed only now because until the varying was fixed (10.32) nothing could see
       * it: every draw of the corpus either writes a constant or samples one fixed texel, and
       * over a constant an orientation is invisible. The sixteen-pixel grid of 10.32 is what
       * it is landed against -- it must turn from (100+x, 200+y, ...) into
       * (100+x, 200+(3-y), ...), the texture mirrored vertically, on both back ends.
       */
      .scale = { WIDTH / 2.0f, -(HEIGHT / 2.0f), 1.0f },
      .translate = { WIDTH / 2.0f, HEIGHT / 2.0f, 0.0f },
   });

   /* max_rt: panfrost sizes its blend state by max_rt + 1 and turns blending OFF for every
    * render target past it, so with the default 0 a shader's writes to colour 1-3 were dropped
    * on the Mali (11-29: clearFragment50 wrote colour 2/3, every target read back 0; softpipe
    * ignores it). rt[0] applies to all (independent_blend_enable is false). */
   void *blend = pipe->create_blend_state(pipe, &(struct pipe_blend_state){
      .rt[0].colormask = PIPE_MASK_RGBA,
      .max_rt = num_rt ? num_rt - 1 : 0,
   });
   pipe->bind_blend_state(pipe, blend);
   pipe->set_blend_color(pipe, &(struct pipe_blend_color){ 0 });
   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){ 0 });
   void *dsa = pipe->create_depth_stencil_alpha_state(pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });
   pipe->bind_depth_stencil_alpha_state(pipe, dsa);
   void *rast = pipe->create_rasterizer_state(pipe, &(struct pipe_rasterizer_state){
      .cull_face = PIPE_FACE_NONE, .scissor = 1, .half_pixel_center = 1, .bottom_edge_rule = 1,
      .depth_clip_near = 1, .depth_clip_far = 1,
   });
   pipe->bind_rasterizer_state(pipe, rast);
   /* 11-29: as in the selftest above (the Mali covered only pixel (0,0) without it) */
   pipe->set_scissor_states(pipe, 0, 1, &(struct pipe_scissor_state){ 0, 0, WIDTH, HEIGHT });

   /* every constant buffer the shader reads, filled with the pattern */
   struct pipe_shader_buffer fsb[32] = { 0 };
   unsigned num_fsb = 0, fsb_mask = 0;
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      unsigned bytes = r->size ? r->size
                               : (r->kind == AIR_RESOURCE_DEVICE_BUFFER ? unsized_buffer_bytes() : 256);
      uint8_t *bits = malloc(bytes);
      unsigned from_file = fill_buffer(r->index, bits, bytes);
      struct pipe_resource *buf = pipe_buffer_create(screen,
                                                     PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_SHADER_BUFFER,
                                                     PIPE_USAGE_DEFAULT, bytes);
      pipe_buffer_write(pipe, buf, 0, bytes, bits);
      pipe->set_constant_buffer(pipe, PIPE_SHADER_FRAGMENT, r->index, false,
                                &(struct pipe_constant_buffer){
                                   .buffer = buf, .buffer_size = bytes,
                                });
      /* 11-29: a fragment shader's device buffer reaches panfrost as an SSBO (the frontend's
       * load_ssbo), and with only the constant-buffer binding panfrost asserted in
       * panfrost_upload_ssbo_sysval (14 QuartzCore fragments). Bound both ways now. */
      if (r->kind == AIR_RESOURCE_DEVICE_BUFFER && r->index < ARRAY_SIZE(fsb)) {
         fsb[r->index] = (struct pipe_shader_buffer){ .buffer = buf, .buffer_size = bytes };
         num_fsb = MAX2(num_fsb, r->index + 1);
         if (r->write)
            fsb_mask |= 1u << r->index;
      }
      if (from_file)
         printf("air_run: %s buffer at index %u, %u bytes, %u of them from "
                "AIR_RUN_BUFFER\n",
                r->kind == AIR_RESOURCE_CONSTANT_BUFFER ? "constant" : "device",
                r->index, bytes, from_file);
      else
         printf("air_run: %s buffer at index %u, %u bytes of (i * 7 + 13) & 0xff\n",
                r->kind == AIR_RESOURCE_CONSTANT_BUFFER ? "constant" : "device",
                r->index, bytes);
      free(bits);
   }
   if (num_fsb)
      pipe->set_shader_buffers(pipe, PIPE_SHADER_FRAGMENT, 0, num_fsb, fsb, fsb_mask);

   /* every sampled texture the shader declares, and a sampler for it */
   unsigned num_tex = 0;
   for (unsigned i = 0; i < info.num_resources; i++)
      if (info.resources[i].kind == AIR_RESOURCE_TEXTURE)
         num_tex = MAX2(num_tex, info.resources[i].index + 1);
   if (num_tex) {
      /* The texture's format follows what the shader samples into: a Metal
       * texture2d<uint> read out of a float texture gives numbers that are
       * neither right nor obviously wrong.
       */
      enum pipe_format tex_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
      bool tex_is_float = true;
      /* and the target, which has to match too: a 3D sample from a 2D
       * texture can come back right by accident, which is not evidence
       */
      enum pipe_texture_target target = PIPE_TEXTURE_2D;
      enum glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
      bool is_array = false;
      /* A SHADOW SAMPLE WANTS A DEPTH TEXTURE, and binding a colour one is not a
       * harmless approximation: GL and Vulkan both leave a shadow lookup on a
       * non-depth texture undefined, and the Adreno says so by ignoring the
       * comparison. The first device run of these cases came back with the TEXEL
       * -- 101 where a comparison must answer 0 or 1, and for `always` and `never`
       * too, which no compare function and no clamp can explain -- against
       * r32g32b32a32_float bound for a Metal depth2d<float>, which is the one thing
       * in that run that was this harness's own doing (docs/dev/air.md 3.3).
       *
       * So a slot a shadow instruction reads gets a real depth texture, and its
       * texels are the only pattern that fits: (x + TEX*y) / 16, which is sixteen
       * distinct values, every one exactly representable in binary32 and inside the
       * [0, 1] a depth format is normalised to. The colour pattern cannot be used --
       * 100 does not fit in a depth texel at all.
       */
      bool shadow = false;
      nir_foreach_function_impl(impl, fs) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type == nir_instr_type_tex &&
                   nir_instr_as_tex(instr)->is_shadow)
                  shadow = true;
            }
         }
      }
      nir_foreach_function_impl(impl, fs) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_tex)
                  continue;
               nir_tex_instr *t = nir_instr_as_tex(instr);
               nir_alu_type base = nir_alu_type_get_base_type(t->dest_type);
               if (base == nir_type_int) {
                  tex_format = PIPE_FORMAT_R32G32B32A32_SINT;
                  tex_is_float = false;
               } else if (base == nir_type_uint) {
                  tex_format = PIPE_FORMAT_R32G32B32A32_UINT;
                  tex_is_float = false;
               }
               dim = t->sampler_dim;
               is_array = t->is_array;
               if (dim == GLSL_SAMPLER_DIM_3D)
                  target = PIPE_TEXTURE_3D;
               else if (dim == GLSL_SAMPLER_DIM_MS)
                  target = PIPE_TEXTURE_2D;   /* refused below */
               goto have_format;
            }
         }
      }
   have_format:;
      /* and a depth format where a comparison reads it, whatever the dest_type said:
       * a shadow sample's result is a comparison and not a texel, so the element type
       * the instruction carries says nothing about the texture's format.
       */
      if (shadow) {
         if (dim != GLSL_SAMPLER_DIM_2D || is_array) {
            fprintf(stderr, "air_run: %s compares against a texture this harness makes no "
                            "depth version of (dim %u%s); it is not run rather than run "
                            "against a colour texture, which is what the Adreno answers "
                            "with the texel\n", name, dim, is_array ? ", array" : "");
            return 1;
         }
         tex_format = PIPE_FORMAT_Z32_FLOAT;
         tex_is_float = true;
      }
      if (dim == GLSL_SAMPLER_DIM_MS) {
         fprintf(stderr, "air_run: %s samples a multisample texture; this harness binds "
                         "none, so it is not run rather than run against the wrong thing\n",
                 name);
         return 1;
      }
      /* 11-29: a cube (not a cube array) too -- 13 of SceneKit's fragment shaders
       * sample one (background_cube_frag, the radiance/irradiance converters). Six
       * faces of TEX_SIZE x TEX_SIZE, face f filled as slice z = f, as the compute
       * path does. */
      bool cube = dim == GLSL_SAMPLER_DIM_CUBE;   /* and a cube array: 2 cubes, 12 layer-faces */
      if (dim != GLSL_SAMPLER_DIM_1D && dim != GLSL_SAMPLER_DIM_2D &&
          dim != GLSL_SAMPLER_DIM_3D && !cube) {
         fprintf(stderr, "air_run: %s samples a texture of a kind this harness does not "
                         "bind (dim %u%s)\n", name, dim, is_array ? ", array" : "");
         return 1;
      }

      /* An ARRAY texture is a different resource and not a 2D one sampled with
       * a third coordinate, so the harness has to make one or the check would
       * be about nothing: a layer index handed to a 2D texture is ignored, and
       * every layer would answer with layer 0's texels. TEX_SIZE layers, filled
       * by the same rule as a 3D texture's slices -- texel (x, y, z) of slot n
       * is (100+x+1000n, 200+y, 300+x+y+z, 400) -- so a lowering that dropped
       * the layer, or put it in the wrong component, comes back with a number
       * from the wrong slice rather than a plausible one.
       *
       * Gallium addresses an array's layers through pipe_box.z and .depth, the
       * same fields a 3D texture's slices use, while the RESOURCE carries them
       * in array_size rather than depth0 -- which is why depth0 and the box's
       * depth part company here.
       */
      if (cube)
         target = is_array ? PIPE_TEXTURE_CUBE_ARRAY : PIPE_TEXTURE_CUBE;
      else if (is_array)
         target = dim == GLSL_SAMPLER_DIM_1D ? PIPE_TEXTURE_1D_ARRAY
                                             : PIPE_TEXTURE_2D_ARRAY;
      else if (dim == GLSL_SAMPLER_DIM_1D)
         target = PIPE_TEXTURE_1D;
      unsigned height = dim == GLSL_SAMPLER_DIM_1D ? 1 : TEX_SIZE;
      unsigned slices = cube ? (is_array ? 12 : 6)
                             : (target == PIPE_TEXTURE_3D || is_array) ? TEX_SIZE : 1;
      unsigned tex_z = slices > 1 ? TEX_Y : 0;

      struct pipe_resource ttempl = {
         .target = target,
         .format = tex_format,
         .width0 = TEX_SIZE, .height0 = height,
         .depth0 = (is_array || cube) ? 1 : slices,
         .array_size = (is_array || cube) ? slices : 1,
         .bind = PIPE_BIND_SAMPLER_VIEW,
      };
      struct pipe_box box = { .width = TEX_SIZE, .height = height, .depth = slices };
      struct pipe_resource *texes[PIPE_MAX_SAMPLERS] = { 0 };
      for (unsigned slot = 0; slot < num_tex && slot < PIPE_MAX_SAMPLERS; slot++) {
         float texels[TEX_SIZE * TEX_SIZE * MAX2(TEX_SIZE, 12) * 4];
         int32_t itexels[TEX_SIZE * TEX_SIZE * MAX2(TEX_SIZE, 12) * 4];
         texes[slot] = screen->resource_create(screen, &ttempl);
         if (shadow) {
            /* one float per texel, not four, and a depth row is a quarter as wide */
            for (unsigned y = 0; y < TEX_SIZE; y++)
               for (unsigned x = 0; x < TEX_SIZE; x++)
                  texels[y * TEX_SIZE + x] = depth_texel_value(x, y);
            pipe->texture_subdata(pipe, texes[slot], 0, PIPE_MAP_WRITE, &box, texels,
                                  TEX_SIZE * sizeof(float),
                                  TEX_SIZE * TEX_SIZE * sizeof(float));
            continue;
         }
         for (unsigned z = 0; z < slices; z++) {
            for (unsigned y = 0; y < height; y++) {
               for (unsigned x = 0; x < TEX_SIZE; x++) {
                  unsigned i = ((z * height + y) * TEX_SIZE + x) * 4;
                  texel_value(slot, x, y, z, &texels[i]);
                  for (unsigned c = 0; c < 4; c++)
                     itexels[i + c] = (int32_t)texels[i + c];
               }
            }
         }
         pipe->texture_subdata(pipe, texes[slot], 0, PIPE_MAP_WRITE, &box,
                               tex_is_float ? (const void *)texels : (const void *)itexels,
                               TEX_SIZE * 4 * sizeof(float),
                               height * TEX_SIZE * 4 * sizeof(float));
      }

      /* the API's sampler where the shader declares none, and its own where it
       * does -- per slot, since a shader may mix the two
       */

      struct pipe_sampler_view *views[PIPE_MAX_SHADER_SAMPLER_VIEWS] = { 0 };
      void *samplers[PIPE_MAX_SAMPLERS] = { 0 };
      bool compare_slot[PIPE_MAX_SAMPLERS] = { 0 };
      compare_sampled_slots(fs, compare_slot, PIPE_MAX_SAMPLERS);
      if (compare_without_a_function(&info, compare_slot, PIPE_MAX_SAMPLERS, name))
         return 1;
      for (unsigned i = 0; i < num_tex && i < PIPE_MAX_SAMPLERS; i++) {
         struct pipe_sampler_view vtempl = { 0 };
         u_sampler_view_default_template(&vtempl, texes[i], texes[i]->format);
         views[i] = pipe->create_sampler_view(pipe, texes[i], &vtempl);
         const struct air_sampler_state *own = NULL;
         struct pipe_sampler_state sst = sampler_for_slot(&info, sp_sampler_slot(i), false,
                                                          compare_slot[i], &own);
         samplers[i] = pipe->create_sampler_state(pipe, &sst);
         if (own)
            print_own_sampler(i, own, compare_slot[i]);
      }
      pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, 0, num_tex, 0, false, views);
      pipe->bind_sampler_states(pipe, PIPE_SHADER_FRAGMENT, 0, num_tex, samplers);
      bind_null_query_word(pipe, PIPE_SHADER_FRAGMENT, &info);

      float want[4];
      texel_value(0, TEX_X, TEX_Y, tex_z, want);
      if (shadow)
         printf("air_run: %u DEPTH texture%s bound: %ux%u %s, texel (x,y) = (x + 4y)/16, "
                "because a shadow sample of a colour texture is undefined and the Adreno "
                "answers it with the texel\n", num_tex, num_tex == 1 ? "" : "s",
                TEX_SIZE, TEX_SIZE, util_format_short_name(tex_format));
      else
      printf("air_run: %u texture%s bound: %ux%ux%u %s%s, texel (x,y,z) of slot n = "
             "(100+x+1000n, 200+y, 300+x+y+z, 400), nearest, clamped\n",
             num_tex, num_tex == 1 ? "" : "s", TEX_SIZE, height, slices,
             util_format_short_name(tex_format),
             is_array ? " array (z is the layer)" : "");
      if (!shadow)
         printf("air_run: expected %.9g %.9g %.9g %.9g  (the centre of texel %u,%u,%u "
                "sampled once)\n", (double)want[0], (double)want[1], (double)want[2],
                (double)want[3], TEX_X, TEX_Y, tex_z);
      /* A comparison's result is not a texel, so no "expected" line is printed for one:
       * the first device run of these cases printed the colour pattern's texel there and
       * the GPU then answered WITH that texel, which read as agreement until the numbers
       * were looked at. The line said what the comparison reads and the device said what
       * it returned, and they were the same sentence.
       */
      for (unsigned i = 0; i < num_tex && i < PIPE_MAX_SAMPLERS; i++)
         if (compare_slot[i]) {
            printf("air_run: sampler %u COMPARES against depth texel (%u,%u) = %.9g, so "
                   "the result is a 0, a 1 or a filtered fraction of them and never a "
                   "texel\n", i, TEX_X, TEX_Y,
                   (double)depth_texel_value(TEX_X, TEX_Y));
            break;
         }
   }

   /* the quad */
   static const float verts[] = {
      -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
   };
   struct pipe_resource *vbuf = pipe_buffer_create(screen, PIPE_BIND_VERTEX_BUFFER,
                                                   PIPE_USAGE_DEFAULT, sizeof(verts));
   pipe_buffer_write(pipe, vbuf, 0, sizeof(verts), verts);
   pipe->set_vertex_buffers(pipe, 1, &(struct pipe_vertex_buffer){
      .buffer.resource = vbuf, .buffer_offset = 0,
   });
   void *velem = pipe->create_vertex_elements_state(pipe, 1,
      &(struct pipe_vertex_element){
         .src_offset = 0, .src_stride = 16, .vertex_buffer_index = 0,
         .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
      });
   pipe->bind_vertex_elements_state(pipe, velem);

   nir_shader *vs = quad_vertex_shader(options, info.num_varyings, fs);
   finalize_for_gallium(vs, screen);
   void *vs_cso = pipe->create_vs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = vs,
   });
   pipe->bind_vs_state(pipe, vs_cso);
   void *fs_cso = pipe->create_fs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = fs,
   });
   pipe->bind_fs_state(pipe, fs_cso);

   union pipe_color_union clear = { .ui = { 0, 0, 0, 0 } };
   pipe->clear(pipe, PIPE_CLEAR_COLOR, NULL, &clear, 0.0, 0);

   struct pipe_draw_info draw = {
      .mode = MESA_PRIM_TRIANGLE_STRIP, .index_bounds_valid = true,
      .max_index = 3, .instance_count = 1,
   };
   struct pipe_draw_start_count_bias sc = { .start = 0, .count = 4 };
   pipe->draw_vbo(pipe, &draw, 0, NULL, &sc, 1);
   if (!finish_or_say_why(screen, pipe, "draw")) {
      fprintf(stderr, "air_run: %s: the draw did not finish, so no pixel here is "
                      "evidence\n", name);
      return 1;
   }

   /* the pixel */
   struct pipe_transfer *xfer;
   void *pix = pipe->texture_map(pipe, target, 0, PIPE_MAP_READ,
                                 &(struct pipe_box){ .width = WIDTH, .height = HEIGHT,
                                                     .depth = 1 }, &xfer);
   if (!pix) {
      fprintf(stderr, "air_run: the render target could not be read back\n");
      return 1;
   }
   /* Named again here, beside the numbers: the line at the top says which
    * screen was created, this one says which screen the pixel just came out
    * of. Neither is proof that no stage in between went software -- --disasm
    * is, by making ir3 print what it compiled.
    */
   printf("air_run: read back from %s (%s)%s\n", screen->get_name(screen), how,
          want_disasm ? ", ir3's instructions are above" : "");
   printf("air_run: the pixel at (0, 0) of render target %u came back as:\n",
          read_rt);
   for (unsigned c = 0; c < rt_comps && c < 4; c++) {
      if (rt_is_half)
         printf("  %.9g\n", (double)_mesa_half_to_float(((uint16_t *)pix)[c]));
      else if (rt_is_float)
         printf("  %.9g\n", (double)((float *)pix)[c]);
      else
         printf("  %u\n", ((uint32_t *)pix)[c]);
   }
   /* AIR_RUN_ALL_PIXELS=1 (11-29): component 0 of all 16 pixels, as raw words / halves, to see
    * which pixels the draw reached (the comparison above reads pixel (0,0) only) */
   {
      const char *e = getenv("AIR_RUN_ALL_PIXELS");
      unsigned bpp = util_format_get_blocksize(templ.format);
      for (unsigned y = 0; e && *e && *e != '0' && y < HEIGHT; y++) {
         printf("air_run: row %u, component 0:", y);
         for (unsigned x = 0; x < WIDTH; x++) {
            const uint8_t *q = (const uint8_t *)pix + y * xfer->stride + x * bpp;
            if (rt_is_half)
               printf(" %.6g", (double)_mesa_half_to_float(*(const uint16_t *)q));
            else if (rt_is_float)
               printf(" %.6g", (double)*(const float *)q);
            else
               printf(" 0x%08x", *(const uint32_t *)q);
         }
         printf("\n");
      }
   }
   pipe->texture_unmap(pipe, xfer);

   /* AIR_RUN_ALL_RT=1: pixel (0,0) of EVERY render target (11-29: clearFragment50 writes
    * colour 2 and 3, whose driver_locations are 0 and 1, and render target 2 came back 0 on
    * the Mali: this says where the writes landed) */
   {
      const char *e = getenv("AIR_RUN_ALL_RT");
      for (unsigned i = 0; e && *e && *e != '0' && i < num_rt; i++) {
         struct pipe_transfer *x2;
         void *p2 = pipe->texture_map(pipe, fb.cbufs[i]->texture, 0, PIPE_MAP_READ,
                                      &(struct pipe_box){ .width = 1, .height = 1, .depth = 1 }, &x2);
         if (!p2)
            continue;
         printf("air_run: render target %u pixel (0,0):", i);
         for (unsigned c = 0; c < 4; c++) {
            if (rt_is_half)
               printf(" %.9g", (double)_mesa_half_to_float(((uint16_t *)p2)[c]));
            else if (rt_is_float)
               printf(" %.9g", (double)((float *)p2)[c]);
            else
               printf(" %u", ((uint32_t *)p2)[c]);
         }
         printf("\n");
         pipe->texture_unmap(pipe, x2);
      }
   }

   printf("air_run: drew %ux%u into %s, %u render target%s\n",
          WIDTH, HEIGHT, util_format_short_name(rt_format), num_rt,
          num_rt == 1 ? "" : "s");

   pipe->destroy(pipe);
   screen->destroy(screen);
   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return 0;
}
