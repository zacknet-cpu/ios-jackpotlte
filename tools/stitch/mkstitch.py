"""mkstitch.py: rebuild MPSCore's stitched visible functions (12-01).
MPSKernelDAG (MPSCore) asks Metal for function-stitching graphs of this shape:
  prefix<Nth>_T(inOut, params, index, numArrays)        = extractValue_T(read_T(inOut, params, setupCoordSizeSrc<N>(inOut, params, index, numArrays)))
  postfixPrimary_T(inOut, params, index, numArrays, v)  = write_T(inOut, params, setupCoordSizeDst0_T(inOut, params, index, numArrays, v))
  postfixPrimaryAccumulate_T(...)                       = accum_T(... same ...)
Writes X.ll + X.bc (llvm-as) per referenced name X and prints the air_run --link list.
usage: mkstitch.py LIB.metallib STUB OUTDIR   -> prints link args for STUB"""
import os, re, subprocess, sys
A2N = os.path.expanduser('~/p13/mesa-host/build/src/compiler/air/air2nir')
ORD = {'Primary': 0, 'Secondary': 1, 'Tertiary': 2, 'Quaternary': 3, 'Quinary': 4}

def ll(lib, fn):
    return subprocess.run([A2N, '--ll', lib, fn], capture_output=True, text=True).stdout

def typedefs(text):
    return [l for l in text.splitlines() if l.startswith('%') and ' = type ' in l]

def arglist(s):
    """the text inside the balanced (...) starting at s[0] == '(' -> list of args"""
    d, cur, out = 0, '', []
    for ch in s:
        if ch == '(':
            d += 1
            if d == 1: continue
        if ch == ')':
            d -= 1
            if d == 0: break
        if ch == ',' and d == 1: out.append(cur.strip()); cur = ''; continue
        if ch in '{[<': d += 0
        cur += ch
    if cur.strip(): out.append(cur.strip())
    return out

def define_as_declare(text, fn):
    m = re.search(r'^define ([^@]*)@%s(\(.*)$' % re.escape(fn), text, re.M)
    ret = m.group(1).replace('internal', '').replace('dso_local', '').strip()
    args = ', '.join(re.sub(r'\s*%\d+$', '', a) for a in arglist(m.group(2)))
    return 'declare %s @%s(%s)' % (ret, fn, args)

def main(lib, stub, out):
    st = ll(lib, stub)
    m = re.search(r'^declare ([^@]+)@([\w]+)\.MTL_VISIBLE_FN_REF(\(.*)$', st, re.M)
    if not m: sys.exit('no MTL_VISIBLE_FN_REF in %s' % stub)
    ret, X, args = m.group(1).replace('local_unnamed_addr', '').strip(), m.group(2), arglist(m.group(3))
    km = re.match(r'(prefix|postfix)(Primary|Secondary|Tertiary|Quaternary|Quinary)(Accumulate)?_(\w+)$', X)
    if not km: sys.exit('unknown stitched name %s' % X)
    kind, nth, acc, T = km.groups()
    tys, decls, body, links = set(typedefs(st)), [], [], []
    def use(fn):
        t = ll(lib, fn)
        if not t: sys.exit('helper %s missing' % fn)
        tys.update(typedefs(t)); decls.append(define_as_declare(t, fn)); links.append('%s:%s' % (lib, fn))
    params = ', '.join('%s %%a%d' % (a, i) for i, a in enumerate(args))
    a = ['%s %%a%d' % (t, i) for i, t in enumerate(args)]
    body.append('  %slot = alloca [128 x i8], align 16')
    if kind == 'prefix':
        if acc: sys.exit('prefix accumulate?')
        src = 'setupCoordSizeSrc%d' % ORD[nth]
        use(src); use('read_' + T); use('extractValue_' + T)
        body.append('  %%cs = call %%struct.CoordSize @%s(%s)' % (src, ', '.join(a[:4])))
        body.append('  %c = extractvalue %struct.CoordSize %cs, 0')
        body.append('  %s = extractvalue %struct.CoordSize %cs, 1')
        body.append('  call void @read_%s(ptr %%slot, %s, %s, <4 x i32> %%c, <4 x i32> %%s)' % (T, a[0], a[1]))
        body.append('  %%v = call %s @extractValue_%s(ptr %%slot)' % (ret, T))
        body.append('  ret %s %%v' % ret)
    else:
        if nth != 'Primary': sys.exit('postfix %s?' % nth)
        dst = 'setupCoordSizeDst0_' + T; op = ('accum_' if acc else 'write_') + T
        use(dst); use(op)
        body.append('  call void @%s(ptr %%slot, %s)' % (dst, ', '.join(a)))
        body.append('  call void @%s(%s, %s, ptr %%slot)' % (op, a[0], a[1]))
        body.append('  ret void')
    if '%struct.CoordSize = type { <4 x i32>, <4 x i32> }' not in tys and kind == 'prefix':
        tys.add('%struct.CoordSize = type { <4 x i32>, <4 x i32> }')
    os.makedirs(out, exist_ok=True)
    src = ['target datalayout = "%s"' % re.search(r'datalayout = "([^"]+)"', st).group(1),
           'target triple = "%s"' % re.search(r'triple = "([^"]+)"', st).group(1), '']
    src += sorted(tys) + [''] + sorted(set(decls)) + ['', 'define %s @%s(%s) {' % (ret, X, params)] + body + ['}', '']
    p = os.path.join(out, X + '.ll'); open(p, 'w').write('\n'.join(src))
    r = subprocess.run(['llvm-as', p, '-o', os.path.join(out, X + '.bc')], capture_output=True, text=True)
    if r.returncode: sys.exit('llvm-as %s: %s' % (X, r.stderr[:400]))
    print(' '.join('--link ' + s for s in ['%s:%s' % (os.path.join(out, X + '.bc'), X)] + links))

if __name__ == '__main__':
    main(*sys.argv[1:4])
