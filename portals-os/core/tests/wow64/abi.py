#!/usr/bin/env python3
"""abi.py DIR [-v]: compares the functions of the 32-bit user-mode library with the mingw-w64 headers.

DIR holds the library compiled with -g and linked with its symbols:
    DIR/portals32g.dll                        tests/wow64/run.sh abi makes it (tools/wow64.sh -g)
For every exported function that a mingw-w64 header declares it checks, from the DWARF information of both
compilations: how many bytes of arguments the function takes off the stack (stdcall: a wrong number breaks the
caller), the size of each argument and of the result, and the layout of the structures the arguments point to,
callbacks included. Exports that take a pointer to a structure with pointers in it as void * or u8 * are listed
with -v ("opaque"): their offsets need a look by eye.
Exit code 1 if there is a difference that tests/wow64/abi.ok does not name.
"""
import bisect, os, re, struct, subprocess, sys, tempfile

CC = 'i686-w64-mingw32-gcc'
HEADERS = '''winsock2.h ws2tcpip.h windows.h winternl.h commctrl.h commdlg.h shlobj.h shellapi.h shlwapi.h ole2.h oleauto.h olectl.h
psapi.h tlhelp32.h dbghelp.h iphlpapi.h winhttp.h bcrypt.h ncrypt.h wincrypt.h winsvc.h aclapi.h sddl.h userenv.h
wtsapi32.h uxtheme.h dwmapi.h setupapi.h cfgmgr32.h newdev.h version.h usp10.h richedit.h mmsystem.h dsound.h xinput.h dinput.h hidsdi.h
mmdeviceapi.h audioclient.h wlanapi.h powrprof.h lmcons.h lmaccess.h lmapibuf.h winspool.h imm.h ntsecapi.h security.h threadpoolapiset.h
stdio.h stdlib.h string.h math.h time.h process.h io.h conio.h direct.h locale.h wchar.h signal.h fcntl.h sys/stat.h sys/timeb.h sys/utime.h fenv.h
credui.h winver.h msi.h msiquery.h netlistmgr.h restartmanager.h appmodel.h wer.h winevt.h'''.split()

# functions of ours that ignore their arguments and that neither the headers nor the import libraries know: bytes of arguments
EXTRA = dict(EventSetInformation=20, RoOriginateLanguageException=12, RoRegisterActivationFactories=16, RoRevokeActivationFactories=4, RoTransformError=12,
             RoUnregisterForApartmentShutdown=4, SetRestrictedErrorInfo=4, SymAddrIncludeInlineTrace=12, SymFromInlineContextW=24, SymGetLineFromInlineContextW=32,
             SymQueryInlineTrace=40, UiaDisconnectProvider=4, UiaGetReservedMixedAttributeValue=4, UiaGetReservedNotSupportedValue=4,
             UiaRaiseActiveTextPositionChangedEvent=8, UiaRaiseAsyncContentLoadedEvent=16, UiaRaiseAutomationEvent=8, UiaRaiseAutomationPropertyChangedEvent=40,
             UiaRaiseNotificationEvent=20, UiaRaiseStructureChangedEvent=16, UiaRaiseTextEditTextChangedEvent=12, UiaReturnRawElementProvider=16,
             GdipBitmapApplyEffect=24, GdipBitmapConvertFormat=24, GdipBitmapCreateApplyEffect=36, GdipBitmapGetHistogram=28, GdipBitmapGetHistogramSize=8,
             GdipConvertToEmfPlus=24, GdipConvertToEmfPlusToFile=28, GdipConvertToEmfPlusToStream=28, GdipCreateEffect=20, GdipDeleteEffect=4, GdipDrawImageFX=28,
             GdipFindFirstImageItem=8, GdipFindNextImageItem=8, GdipFontCollectionEnumerable=12, GdipFontCollectionEnumerate=20, GdipGetEffectParameterSize=8,
             GdipGetEffectParameters=12, GdipGetImageItemData=8, GdipGraphicsSetAbort=8, GdipImageSetAbort=8, GdipInitializePalette=20, GdipSetEffectParameters=12,
             GdipSetImageAttributesICMMode=8)

def run(*a):
    return subprocess.run(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

# ---- DWARF as objdump prints it -------------------------------------------------------------------------------
class Die:
    __slots__ = ('tag', 'a', 'kids')
    def __init__(s, tag): s.tag, s.a, s.kids = tag, {}, []
HEAD = re.compile(rb'^ <(\w+)><(\w+)>: Abbrev Number: (\d+)(?: \((\w+)\))?')
ATTR = re.compile(rb'^    <\w+>\s+(DW_AT_\w+)\s*: (.*)$')
WANT = {b'DW_AT_name', b'DW_AT_type', b'DW_AT_byte_size', b'DW_AT_data_member_location', b'DW_AT_upper_bound', b'DW_AT_count', b'DW_AT_low_pc',
        b'DW_AT_abstract_origin', b'DW_AT_specification', b'DW_AT_declaration', b'DW_AT_encoding', b'DW_AT_bit_size', b'DW_AT_data_bit_offset', b'DW_AT_prototyped'}
def dwarf(path):
    """offset -> Die, for one file"""
    p = subprocess.Popen(['i686-w64-mingw32-objdump', '--dwarf=info', path], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    dies, stack, d = {}, [], None
    for l in p.stdout:
        if l.startswith(b' <'):
            m = HEAD.match(l)
            if not m: continue
            lev = int(m[1], 16)
            if m[3] == b'0': d = None; continue
            d = Die(m[4])
            dies[int(m[2], 16)] = d
            del stack[lev:]
            if stack: stack[-1].kids.append(d)
            stack.append(d)
        elif d is not None and l.startswith(b'    <'):
            m = ATTR.match(l)
            if m and m[1] in WANT:
                v = m[2].strip()
                if m[1] == b'DW_AT_name' and v.startswith(b'(indirect'): v = v.split(b': ', 1)[1]
                d.a[m[1][6:].decode()] = v.decode('latin1').strip()
    p.wait()
    return dies

class Types:
    def __init__(s, dies): s.d = dies
    def ref(s, d, k='type'):
        v = d.a.get(k)
        return s.d.get(int(v.strip('<>'), 0)) if v else None
    def strip(s, t):
        while t is not None and t.tag in (b'DW_TAG_typedef', b'DW_TAG_const_type', b'DW_TAG_volatile_type', b'DW_TAG_restrict_type'): t = s.ref(t)
        return t
    def size(s, t):
        t = s.strip(t)
        if t is None: return 0
        if t.tag == b'DW_TAG_array_type':
            n = 1
            for k in t.kids:
                if k.tag == b'DW_TAG_subrange_type':
                    c = k.a.get('count')
                    n *= int(c, 0) if c else int(k.a.get('upper_bound', '-1'), 0) + 1 if k.a.get('upper_bound', 'x')[:1].isdigit() else 0
            return n * s.size(s.ref(t))
        if t.a.get('name') == 'long double': return 8                # Microsoft's long double is a double
        return int(t.a.get('byte_size', '0'), 0)
    def fields(s, t, base=0, depth=0):
        """[(offset, size, kind, type)]: kind p pointer, n number, f floating"""
        t = s.strip(t)
        if t is None or depth > 6: return []
        if t.tag == b'DW_TAG_structure_type' or t.tag == b'DW_TAG_union_type':
            out = []
            for k in t.kids:
                if k.tag != b'DW_TAG_member': continue
                at = int(k.a.get('data_member_location', '0').split()[0], 0)
                if 'bit_size' in k.a: at = int(k.a.get('data_bit_offset', '0'), 0) // 32 * 4
                out += s.fields(s.ref(k), base + at, depth + 1)
            return out
        if t.tag == b'DW_TAG_array_type':
            e = s.ref(t); n = s.size(e); total = s.size(t)
            if not n: return []
            out = []
            for i in range(min(total // n, 64)): out += s.fields(e, base + i * n, depth + 1)
            return out
        n = s.size(t)
        kind = 'p' if t.tag == b'DW_TAG_pointer_type' else 'f' if t.a.get('encoding', '').startswith('4') else 'n'
        return [(base, n, kind, t)]
    def is_struct(s, t):
        t = s.strip(t)
        return t is not None and t.tag in (b'DW_TAG_structure_type', b'DW_TAG_union_type') and len(t.kids) > 0
    def name(s, t):
        q = t
        while q is not None and q.tag != b'DW_TAG_typedef' and not q.a.get('name'): q = s.ref(q)
        return q.a.get('name', '?') if q is not None else 'void'

def flat(T, t):
    """the layout as a set of words: offset -> (size, pointer?)"""
    o = {}
    for at, n, k, ty in T.fields(t): o.setdefault(at, (n, k, ty))
    return o

def compare(A, a, B, b, path, out, opaque, seen, depth=0):
    """our type a against the reference b (types of arguments, fields)"""
    a, b = A.strip(a), B.strip(b)
    if a is None or b is None: return
    if a.tag != b'DW_TAG_pointer_type' or b.tag != b'DW_TAG_pointer_type': return
    pa, pb = A.strip(A.ref(a)), B.strip(B.ref(b))
    if pb is None or pa is pb: return
    key = (id(pa), id(pb))
    if key in seen or depth > 4: return
    seen.add(key)
    if pb.tag == b'DW_TAG_subroutine_type':
        if pa is not None and pa.tag == b'DW_TAG_subroutine_type': callback(A, pa, B, pb, path, out, opaque, seen, depth + 1)
        elif pa is not None and pa.tag != b'DW_TAG_pointer_type': opaque.append((path, 'callback'))
        return
    if B.is_struct(pb):
        if not A.is_struct(pa):
            if any(k == 'p' for _, _, k, _ in B.fields(pb)): opaque.append((path, B.name(B.ref(b))))
            return
        fa, fb = flat(A, pa), flat(B, pb)
        sa, sb = A.size(pa), B.size(pb)
        bad = []
        for at in sorted(set(fa) & set(fb)):
            x, y = fa[at], fb[at]
            if x[0] == 1 and y[0] > 1 and x[2].a.get('name', '').startswith('unsigned'): opaque.append(('%s+%d' % (path, at), 'bytes')); break
            if x[0] != y[0]:
                bad.append('+%d: %d bytes, not %d' % (at, x[0], y[0]))
        for at in sorted(set(fb) - set(fa)):
            if at < sa and not any(o <= at < o + v[0] for o, v in fa.items()): bad.append('+%d: a field of %d bytes is missing' % (at, fb[at][0]))
        for at in sorted(set(fa) - set(fb)):
            if fa[at][0] >= 4 and at < sb and any(o < at < o + v[0] for o, v in fb.items()) : bad.append('+%d: inside another field' % at)
        if sa > sb: bad.append('%d bytes, not %d' % (sa, sb))
        elif sa < sb and not bad and sb % max(sa, 1) == 0 and sa < sb: pass
        if bad: out.append('%s: %s: %s' % (path, B.name(B.ref(b)), '; '.join(bad[:4])))
        for at in sorted(set(fa) & set(fb)):
            if fa[at][1] == 'p' and fb[at][1] == 'p': compare(A, fa[at][2], B, fb[at][2], '%s+%d' % (path, at), out, opaque, seen, depth + 1)
    elif pb.tag == b'DW_TAG_pointer_type': compare(A, pa, B, pb, path + '*', out, opaque, seen, depth + 1)
    elif pa is not None and A.size(pa) and B.size(pb) and pa.tag == b'DW_TAG_base_type':
        if A.size(pa) > B.size(pb): out.append('%s: points to %d bytes, not %d (%s)' % (path, A.size(pa), B.size(pb), B.name(B.ref(b))))
        elif A.size(pa) < B.size(pb) and A.size(pa) != 1: out.append('%s: points to only %d bytes, not %d (%s)' % (path, A.size(pa), B.size(pb), B.name(B.ref(b))))

def params(d): return [k for k in d.kids if k.tag == b'DW_TAG_formal_parameter'], any(k.tag == b'DW_TAG_unspecified_parameters' for k in d.kids)
def callback(A, a, B, b, path, out, opaque, seen, depth=0):
    pa, va = params(a); pb, vb = params(b)
    if not pa and 'prototyped' not in a.a: return
    slots = lambda T, p: [(T.size(T.ref(k)) + 3) & ~3 for k in p]
    x, y = slots(A, pa), slots(B, pb)
    if x != y and not (va or vb): out.append('%s: arguments of %s bytes, not %s' % (path, x, y)); return
    ra, rb = A.strip(A.ref(a)), B.strip(B.ref(b))
    if ra is not None and rb is not None and A.size(ra) != B.size(rb) and max(A.size(ra), B.size(rb)) > 4: out.append('%s: returns %d bytes, not %d' % (path, A.size(ra), B.size(rb)))
    for i, (k, l) in enumerate(zip(pa, pb)): compare(A, A.ref(k), B, B.ref(l), '%s arg %d' % (path, i + 1), out, opaque, seen, depth)

# ---- the library ----------------------------------------------------------------------------------------------
def exports(path):
    """{(dll, name): symbol}"""
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    nsec, _, symoff, nsym, optsz = struct.unpack_from('<HIIIH', d, pe + 6)
    base = struct.unpack_from('<I', d, pe + 24 + 28)[0]
    secs = [struct.unpack_from('<8sIIII', d, pe + 24 + optsz + 40 * i) for i in range(nsec)]
    def off(va):
        for n, vs, rva, rs, ro in secs:
            if rva <= va - base < rva + max(vs, rs): return ro + va - base - rva
        raise ValueError(hex(va))
    u32 = lambda va: struct.unpack_from('<I', d, off(va))[0]
    def cstr(va): o = off(va); return d[o:d.index(b'\0', o)].decode()
    strs = symoff + 18 * nsym
    syms, by, i = {}, {}, 0
    while i < nsym:
        raw, val, sec, typ, cl, aux = struct.unpack_from('<8sIhHBB', d, symoff + 18 * i)
        if raw[:4] == b'\0\0\0\0': o = strs + struct.unpack_from('<I', raw, 4)[0]; n = d[o:d.index(b'\0', o)].decode()
        else: n = raw.rstrip(b'\0').decode('latin1')
        if sec > 0 and cl in (2, 3) and not n.startswith('.'):
            va = base + secs[sec - 1][2] + val
            syms[n] = va; by.setdefault(va, n)
        i += 1 + aux
    out = {}
    def table(dll, va):
        while u32(va): out.setdefault((dll, cstr(u32(va))), by.get(u32(va + 4), '?')); va += 8
    for t, dll in (('_k32_tables', 'kernel32.dll'), ('_crt_tables', 'ucrtbase.dll'), ('_nt_tables', 'ntdll.dll')):
        va = syms[t]
        while u32(va): table(dll, u32(va)); va += 4
    p, e = syms['_udll_start'] + 4, syms['_udll_end']
    while p < e:
        if u32(p): table(cstr(u32(u32(p))), u32(u32(p) + 4))
        p += 4
    return out

def reference(names, tmp, kind=b'DW_TAG_subroutine_type'):
    """a compilation that uses every name a header declares"""
    names = sorted(n for n in names if re.fullmatch(r'[A-Za-z_]\w*', n))
    src = os.path.join(tmp, 'ref.c')
    def write(ns):
        with open(src, 'w') as f:
            f.write('#define WINVER 0x0A00\n#define _WIN32_WINNT 0x0A00\n#define _WIN32_IE 0x0A00\n#define NTDDI_VERSION 0x0A000006\n#define SECURITY_WIN32\n#define DIRECTINPUT_VERSION 0x0800\n#define PSAPI_VERSION 2\n#define COBJMACROS\n#define __USE_MINGW_ANSI_STDIO 0\n')
            for h in HEADERS: f.write('#if __has_include(<%s>)\n#include <%s>\n#endif\n' % (h, h))
            f.write('#line 1 "names"\n')
            for n in ns: f.write('__typeof__(%s) *p_%s;\n' % (n, n))
    write(names)
    r = run(CC, '-w', '-fmax-errors=0', '-fno-builtin', '-fsyntax-only', src)
    bad = {int(m) for m in re.findall(rb'^names:(\d+):\d+: error', r.stderr, re.M)}
    other = [l for l in r.stderr.split(b'\n') if b' error' in l and not l.startswith(b'names:')]
    if other: sys.exit('abi: the headers: ' + other[0].decode())
    good = [n for i, n in enumerate(names) if i + 1 not in bad]
    write(good)
    o = os.path.join(tmp, 'ref.o')
    r = run(CC, '-w', '-g', '-fno-builtin', '-c', '-o', o, src)
    if r.returncode: sys.exit('abi: ' + r.stderr.decode()[:600])
    T = Types(dwarf(o))
    fns = {}
    for d in T.d.values():
        if d.tag == b'DW_TAG_variable' and d.a.get('name', '').startswith('p_'):
            t = T.strip(T.ref(d))
            t = T.strip(T.ref(t)) if t is not None else None
            if t is not None and t.tag == kind: fns[d.a['name'][2:]] = t
    return T, fns

def implibs(dlls):
    """{(dll, name): N} from the import libraries: _name@N"""
    out = {}
    for dll in dlls:
        lib = '/usr/i686-w64-mingw32/lib/lib%s.a' % dll[:-4]
        if not os.path.exists(lib): continue
        for m in re.finditer(rb'__imp__(\w+?)(?:@(\d+))?$', run('i686-w64-mingw32-nm', lib).stdout, re.M):
            if m[2] is not None: out[(dll, m[1].decode())] = int(m[2])
    return out

def main():
    verbose = '-v' in sys.argv
    where = [a for a in sys.argv[1:] if a[0] != '-'][0]
    lib = os.path.join(where, 'portals32g.dll')
    ex = exports(lib)
    ok = {}
    okf = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'abi.ok')
    if os.path.exists(okf):
        for l in open(okf):
            l = l.split('#')[0].split()
            if l: ok[l[0]] = 1
    fails, opaque = {}, []
    users = {}
    for (dll, n), s in ex.items(): users.setdefault(s, set()).add(n)
    A = Types(dwarf(lib))
    funcs = {}
    for d in A.d.values():
        if d.tag == b'DW_TAG_subprogram' and 'name' in d.a and 'declaration' not in d.a: funcs.setdefault(d.a['name'], d)
    with tempfile.TemporaryDirectory() as tmp: B, ref = reference({n for _, n in ex}, tmp)
    def slots(T, d): return sum((T.size(T.ref(k)) + 3) & ~3 for k in params(d)[0])
    stubs = {}
    # 1. stdcall: bytes taken off the stack
    refn = implibs({d for d, _ in ex})
    n1 = 0
    for (dll, n), s in sorted(ex.items()):
        r = refn.get((dll, n), EXTRA.get(n))
        if r is None: continue
        n1 += 1
        m = re.search(r'@(\d+)$', s)
        if not m: fails.setdefault(n, []).append('%s: is not stdcall (%s)' % (dll, s))
        elif int(m[1]) != r:
            have = int(m[1])
            if n in ref and slots(B, ref[n]) == have: continue          # the import library is wrong
            if have == 0 or len(users[s]) > 1:                          # it ignores its arguments: a stub
                if stubs.setdefault(n, (r, have, s)) != (r, have, s): sys.exit('abi: two kinds of %s' % n)
            else: fails.setdefault(n, []).append('%s: takes %s bytes, not %d (%s)' % (dll, m[1], r, s))
    # 2. types
    n2 = 0
    done = set()
    for (dll, n), s in sorted(ex.items()):
        t = ref.get(n)
        f = funcs.get(re.sub(r'@\d+$', '', s)[1:])
        if t is None or f is None or (n, s) in done: continue
        done.add((n, s)); n2 += 1
        m = re.search(r'@(\d+)$', s)
        if n not in stubs and m and (int(m[1]) == 0 or len(users[s]) > 1) and slots(B, t) != int(m[1]) and not params(t)[1]: stubs[n] = (slots(B, t), int(m[1]), s)
        if n in stubs: continue
        out, op = [], []
        callback(A, f, B, t, '', out, op, set())
        for o in out: fails.setdefault(n, []).append('(%s) %s' % (s, o))
        opaque += [(n, p, k) for p, k in op]
    # 3. structures by their names: OPENFILENAME_ here is OPENFILENAMEW there
    mine = {}
    for d in A.d.values():
        if d.tag == b'DW_TAG_typedef' and 'name' in d.a:
            t = A.strip(d)
            if t is not None and t.tag == b'DW_TAG_structure_type' and A.is_struct(t) and any(k in 'p' for _, _, k, _ in A.fields(t)): mine.setdefault((d.a['name'], tuple(x[:3] for x in A.fields(t))), t)
    def names(n):
        b = n.rstrip('_')
        for v in ([b] if b[-1:] in 'WA' else []) + [b + 'W', b, b + 'A', b + '_LH', 'LV' + b, 'NM' + b, b.upper(), b.upper() + 'W']: yield v
    with tempfile.TemporaryDirectory() as tmp: B, st = reference({v for n, _ in mine for v in names(n)}, tmp, b'DW_TAG_structure_type')
    n3 = 0
    other = []
    for (n, _), t in sorted(mine.items(), key=lambda x: x[0]):
        r = next((st[v] for v in names(n) if v in st), None)
        if r is None: other.append(n); continue
        n3 += 1
        fa, fb = [x[:3] for x in A.fields(t)], [x[:3] for x in B.fields(r)]
        da, db = {x[0]: x for x in fa}, {x[0]: x for x in fb}
        bad = ['+%d: %d bytes, not %d' % (o, da[o][1], db[o][1]) for o in sorted(set(da) & set(db)) if da[o][1] != db[o][1]]
        bad += ['+%d: no such field' % o for o in sorted(set(da) - set(db)) if da[o][2] == 'p' and o < B.size(r)]
        if A.size(t) != B.size(r): bad.append('%d bytes, not %d' % (A.size(t), B.size(r)))
        if bad: fails.setdefault('struct:' + n, []).append('; '.join(bad[:5]))
    if verbose: print('---- structures no header names:', ' '.join(sorted(set(other))))
    inc = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../src/user/stubs32.inc')
    text = '/* Written by tests/wow64/abi.py --stubs: functions that ignore their arguments, and how many bytes of them there are. */\n' + \
           ''.join('S(%s, %d, %d)\n' % (n, stubs[n][0], stubs[n][1]) for n in sorted(stubs))
    if '--stubs' in sys.argv: open(inc, 'w').write(text)
    elif not os.path.exists(inc) or open(inc).read() != text: fails.setdefault('stubs32.inc', []).append('is out of date: abi.py DIR --stubs')
    if verbose:
        print('---- ignore their arguments, and nothing says how many they have')
        for (dll, n), s in sorted(ex.items()):
            m = re.search(r'@(\d+)$', s)
            if n not in stubs and not n.startswith('Portals') and n not in ref and (dll, n) not in refn and m and (int(m[1]) == 0 or len(users[s]) > 2): print('?? %s %s %s' % (dll, n, s))
    bad = 0
    for n in sorted(fails):
        if n in ok: continue
        for t in fails[n]: print('%-34s %s' % (n, t)); bad += 1
    if verbose:
        print('---- opaque')
        for o in opaque: print('%-34s%s %s' % o)
    print('abi: %d exports, %d compared with import libraries, %d with headers, %d structures; %d differences, %d known, %d opaque' % (len(ex), n1, n2, n3, bad, len(set(fails) & set(ok)), len(opaque)))
    return bad != 0
if __name__ == '__main__': sys.exit(main())
