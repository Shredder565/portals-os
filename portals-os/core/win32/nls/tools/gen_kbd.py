#!/usr/bin/env python3
"""gen_kbd.py - the keyboard layouts -> ../kbddata.inc. Usage: gen_kbd.py > ../kbddata.inc;  gen_kbd.py --check compares the plain
and the Shift level with the xkeyboard-config of this machine (/usr/share/X11/xkb), if it is there.

The layouts are written down here from the national standards and what is printed on the keys (DIN 2137, BS 4822, NF Z71-300,
UNE 71101, ABNT NBR 10346, SFS 5966, JIS X 6002, TS 2117, GOST 6431, SI 1452 ...). Four rows of keys: the digits (scan codes
29, 02-0D), Q (10-1B), A (1E-28, 2B), Z (56, 2C-35), then the keys only Brazil and Japan have (73, 7D). In a row: @x is a dead
key, @@ is @, U+2400 is nothing. altgr: "scancode character". vk: the virtual keys of the keys that are not letters or
digits where they differ from the US ones; programs use them for shortcuts."""
import sys, re
SC = [0x29] + list(range(2, 14)) + list(range(0x10, 0x1C)) + list(range(0x1E, 0x29)) + [0x2B, 0x56] + list(range(0x2C, 0x36)) + [0x73, 0x7D]
NO = '\u2400'
L = []
def lay(klid, name, xkb, base, shift, altgr='', shaltgr='', vk='', caps=0, dec='.', rtl=0): L.append(dict(klid=klid, name=name, xkb=xkb, base=base, shift=shift, altgr=altgr, shaltgr=shaltgr, vk=vk, caps=caps, dec=dec, rtl=rtl))
US = (r"`1234567890-=qwertyuiop[]asdfghjkl;'\\zxcvbnm,./", r'~!@@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:"||ZXCVBNM<>?')
lay(0x409, 'US', 'us', *US)
lay(0x20409, 'United States-International', 'us(intl)', r"@`1234567890-=qwertyuiop[]asdfghjkl;@'\\zxcvbnm,./", r'@~!@@#$%@^&*()_+QWERTYUIOP{}ASDFGHJKL:@"||ZXCVBNM<>?',
    '02¡03²04³05¤06€07¼08½09¾0A‘0B’0C¥0D×10ä11å12é13®14þ15ü16ú17í18ó19ö1A«1B»1Eá1Fß20ð26ø27¶28´2B¬2Cæ2E©31ñ32µ33ç35¿', '02¹05£0D÷10Ä11Å12É14Þ15Ü16Ú17Í18Ó19Ö1EÁ1F§20Ð26Ø27°28¨2B¦2CÆ2E¢31Ñ33Ç')
lay(0x809, 'United Kingdom', 'gb', r"`1234567890-=qwertyuiop[]asdfghjkl;'#\zxcvbnm,./", r'¬!"£$%^&*()_+QWERTYUIOP{}ASDFGHJKL:@@~|ZXCVBNM<>?', '29¦05€12é16ú17í18ó1Eá', '12É16Ú17Í18Ó1EÁ', '29DF 28C0 2BDE 56DC')
NORD = '29DC 0CBB 0DDB 1ADD 1BBA 27C0 28DE 2BBF'
WEST = '29DC 0CDB 0DDD 1ABA 1BBB 27C0 28DE 2BBF'
lay(0x407, 'German', 'de', "@^1234567890ß@´qwertzuiopü+asdfghjklöä#<yxcvbnm,.-", '°!"§$%&/()=?@`QWERTZUIOPÜ*ASDFGHJKLÖÄ\'>YXCVBNM;:_', '03²04³08{09[0A]0B}0C\\10@12€1B~32µ56|', '0Cẞ', WEST, dec=',')
lay(0x807, 'Swiss German', 'ch', "§1234567890'@^qwertzuiopü@¨asdfghjklöä$<yxcvbnm,.-", '°+"*ç%&/()=?@`QWERTZUIOPè!ASDFGHJKLéà£>YXCVBNM;:_', '02¦03@04#07¬08|09¢0C@´0D@~12€1A[1B]28{2B}56\\', '', '29BF 0CDB 0DDD 1ABA 1BC0 27DE 28DC 2BDF', 2)
lay(0x100C, 'Swiss French', 'ch(fr)', "§1234567890'@^qwertzuiopè@¨asdfghjkléà$<yxcvbnm,.-", '°+"*ç%&/()=?@`QWERTZUIOPü!ASDFGHJKLöä£>YXCVBNM;:_', '02¦03@04#07¬08|09¢0C@´0D@~12€1A[1B]28{2B}56\\', '', '29BF 0CDB 0DDD 1ABA 1BC0 27DE 28DC 2BDF', 2)
lay(0x40C, 'French', 'fr', "²&é\"'(-è_çà)=azertyuiop@^$qsdfghjklmù*<wxcvbn,;:!", NO + '1234567890°+AZERTYUIOP@¨£QSDFGHJKLM%µ>WXCVBN?./§', '03@~04#05{06[07|08@`09\\0A^0B@0C]0D}12€1B¤', '', '29DE 0CDB 0DBB 1ADD 1BBA 28C0 2BDC 32BC 33BE 34BF 35DF', 1)
lay(0x1009, 'Canadian French', 'ca(fr)', "#1234567890-=qwertyuiop@^@¸asdfghjkl;@`<«zxcvbnm,.é", '|!"/$%?&*()_+QWERTYUIOP@^@¨ASDFGHJKL:@`>»ZXCVBNM\'.É', '29\\02±03@04£05¢06¤07¬08¦09²0A³0B¼0C½0D¾18§19¶1A[1B]27~28{2B}56°32µ33¯34\u00AD35@´', '', '29DE 28C0 2BDC', 0, ',')
lay(0x40A, 'Spanish', 'es', "º1234567890'¡qwertyuiop@`+asdfghjklñ@´ç<zxcvbnm,.-", 'ª!"·$%&/()=?¿QWERTYUIOP@^*ASDFGHJKLÑ@¨Ç>ZXCVBNM;:_', '29\\02|03@04#05@~06€07¬12€1A[1B]28{2B}', '', WEST, dec='.')
lay(0x80A, 'Latin American', 'latam', "|1234567890'¿qwertyuiop@´+asdfghjklñ{}<zxcvbnm,.-", '°!"#$%&/()=?¡QWERTYUIOP@¨*ASDFGHJKLÑ[]>ZXCVBNM;:_', '29¬0C\\10@1B~28@^2B@`', '', WEST)
lay(0x410, 'Italian', 'it', "\\1234567890'ìqwertyuiopè+asdfghjklòàù<zxcvbnm,.-", '|!"£$%&/()=?^QWERTYUIOPé*ASDFGHJKLç°§>ZXCVBNM;:_', '06€12€1A[1B]27@28#', '1A{1B}', WEST)
lay(0x416, 'Portuguese (Brazil ABNT2)', 'br', "'1234567890-=qwertyuiop@´[asdfghjklç@~]\\zxcvbnm,.;/", '"!@@#$%@¨&*()_+QWERTYUIOP@`{ASDFGHJKLÇ@^}|ZXCVBNM<>:?', '02¹03²04³05£06¢07¬0D§10/11?12°1Bª2Bº2E₢73°', '', '29C0 1ADB 1BDD 27BA 28DE 2BDC 56E2 35BF 73C1', dec=',')
lay(0x816, 'Portuguese', 'pt', "\\1234567890'«qwertyuiop+@´asdfghjklçº@~<zxcvbnm,.-", '|!"#$%&/()=?»QWERTYUIOP*@`ASDFGHJKLÇª@^>ZXCVBNM;:_', '03@04£05§06€08{09[0A]0B}12€1A@¨', '', '29DC 0CDB 0DDD 1ABB 1BBA 27C0 28DE 2BBF')
lay(0x415, 'Polish (Programmers)', 'pl', *US, '12ę16€18ó1Eą1Fś26ł2Cż2Dź2Eć31ń', '12Ę18Ó1EĄ1FŚ26Ł2CŻ2DŹ2EĆ31Ń', dec=',')
lay(0x41D, 'Swedish', 'se', "§1234567890+@´qwertyuiopå@¨asdfghjklöä'<zxcvbnm,.-", '½!"#¤%&/()=?@`QWERTYUIOPÅ@^ASDFGHJKLÖÄ*>ZXCVBNM;:_', '03@04£05$06€08{09[0A]0B}0C\\12€1B@~32µ56|', '', NORD, dec=',')
lay(0x40B, 'Finnish', 'fi(classic)', *[L[-1][k] for k in ('base', 'shift', 'altgr', 'shaltgr')], NORD, dec=',')
lay(0x406, 'Danish', 'dk', "½1234567890+@´qwertyuiopå@¨asdfghjklæø'<zxcvbnm,.-", '§!"#¤%&/()=?@`QWERTYUIOPÅ@^ASDFGHJKLÆØ*>ZXCVBNM;:_', '03@04£05$06€08{09[0A]0B}0D|12€1B@~32µ56\\', '', NORD, dec=',')
lay(0x414, 'Norwegian', 'no', "|1234567890+\\qwertyuiopå@¨asdfghjkløæ'<zxcvbnm,.-", '§!"#¤%&/()=?@`QWERTYUIOPÅ@^ASDFGHJKLØÆ*>ZXCVBNM;:_', '03@04£05$06€08{09[0A]0B}0D@´12€1B@~32µ', '', NORD, dec=',')
lay(0x41F, 'Turkish Q', 'tr', "\"1234567890*-qwertyuıopğüasdfghjklşi,<zxcvbnmöç.", "é!'@^+%&/()=?_QWERTYUIOPĞÜASDFGHJKLŞİ;>ZXCVBNMÖÇ:", '29<02>03£04#05$06½08{09[0A]0B}0C\\0D|10@12€14₺17i1A@¨1B@~1Eæ1Fß27@´2B@`56|', '1EÆ',
    '29C0 0CDF 0DBD 1ADB 1BDD 27BA 28DE 2BBC 33BF 34DC 35BE', dec=',')
lay(0x405, 'Czech', 'cz', ";+ěščřžýáíé=@´qwertzuiopú)asdfghjklů§@¨\\yxcvbnm,.-", '@°1234567890%@ˇQWERTZUIOP/(ASDFGHJKL"!\'|YXCVBNM?:_', '02~03@ˇ04@^05@˘06@°07@˛08@`09@˙0A@´0B@˝0C@¨0D@¸10\\11|12€1A÷1B×1Fđ20Đ21[22]25ł26Ł27$28ß2B¤2D#2E&2F@30{31}33<34>35*', '',
    '29C0 0CBB 0DBF 1ADB 1BDD 27BA 28DE 2BDC 56E2', 2, ',')
lay(0x40E, 'Hungarian', 'hu', "0123456789öüóqwertzuiopőúasdfghjkléáűíyxcvbnm,.-", '§\'"+!%/=()ÖÜÓQWERTZUIOPŐÚASDFGHJKLÉÁŰÍYXCVBNM?:_', '02~03@ˇ04@^05@˘06@°07@˛08@`09@˙0A@´0B@˝0C@¨0D@¸10\\11|12Ä16€17Í1A÷1B×1Eä1Fđ20Đ21[22]24í25ł26Ł27$28ß2B¤56<2C>2D#2E&2F@30{31}33;35*', '',
    '2930 0231 0332 0433 0534 0635 0736 0837 0938 0A39 0BC0 0CBF 0DBB 1ADB 1BDD 27BA 28DE 2BDC 56E2', dec=',')
lay(0x408, 'Greek', 'gr', "`1234567890-=;ςερτυθιοπ[]ασδφγηξκλ@΄'\\<ζχψωβνμ,./", '~!@@#$%^&*()_+:@΅ΕΡΤΥΘΙΟΠ{}ΑΣΔΦΓΗΞΚΛ@¨"|>ΖΧΨΩΒΝΜ<>?', '03²04³05£06§07¶09¤0A¦0B°0C±0D½12€1A«1B»', dec=',')
lay(0x419, 'Russian', 'ru', "ё1234567890-=йцукенгшщзхъфывапролджэ\\\\ячсмитьбю.", 'Ё!"№;%:?*()_+ЙЦУКЕНГШЩЗХЪФЫВАПРОЛДЖЭ//ЯЧСМИТЬБЮ,', '09₽', dec=',')
lay(0x422, 'Ukrainian', 'ua', "'1234567890-=йцукенгшщзхїфівапролджє\\ґячсмитьбю.", '₴!"№;%:?*()_+ЙЦУКЕНГШЩЗХЇФІВАПРОЛДЖЄ/ҐЯЧСМИТЬБЮ,', '16ґ', '16Ґ', dec=',')
lay(0x401, 'Arabic (101)', 'ara', "ذ1234567890-=ضصثقفغعهخحجدشسيبلاتنمكط\\\\ئءؤر\uE010ىةوزظ", "\u0651!@@#$%^&*)(_+\u064E\u064B\u064F\u064C\uE011إ‘÷×؛<>\u0650\u064D][\uE012أـ،/:\"||~\u0652}{\uE013آ’,.؟", rtl=1)
lay(0x40D, 'Hebrew', 'il', ";1234567890-=/'קראטוןםפ][שדגכעיחלךף,\\\\זסבהנמצתץ.", '~!@@#$%^&*)(_+QWERTYUIOP}{ASDFGHJKL:"||ZXCVBNM><?', '05₪12€', rtl=1)
lay(0x411, 'Japanese (106/109 key)', 'jp', NO + "1234567890-^qwertyuiop@@[asdfghjkl;:]" + NO + "zxcvbnm,./\\\\", NO + '!"#$%&\'()' + NO + "=~QWERTYUIOP`{ASDFGHJKL+*}" + NO + 'ZXCVBNM<>?_|', vk='0CBD 0DDE 1AC0 1BDB 27BB 28BA 2BDD 73E2 7DDC')
lay(0x412, 'Korean (Latin letters)', 'us', *US)
lay(0x804, 'Chinese (Simplified) - US', 'us', *US)
lay(0x404, 'Chinese (Traditional) - US', 'us', *US)
# dead key: shown alone, letters it makes
DEAD = {'´': 'aáeéiíoóuúyýcćnńsśzźlĺrŕgǵwẃAÁEÉIÍOÓUÚYÝCĆNŃSŚZŹLĹRŔGǴWẂæǽÆǼøǿØǾ', '`': 'aàeèiìoòuùnǹwẁyỳAÀEÈIÌOÒUÙNǸWẀYỲ', '^': 'aâeêiîoôuûcĉgĝhĥjĵsŝwŵyŷzẑAÂEÊIÎOÔUÛCĈGĜHĤJĴSŜWŴYŶZẐ',
    '¨': 'aäeëiïoöuüyÿAÄEËIÏOÖUÜYŸιϊυϋΙΪΥΫ', '~': 'aãnñoõiĩuũyỹeẽAÃNÑOÕIĨUŨYỸEẼ', 'ˇ': 'cčdďeěnňrřsštťzžlľgǧaǎiǐoǒuǔCČDĎEĚNŇRŘSŠTŤZŽLĽGǦAǍIǏOǑUǓ', '˘': 'aăgğuŭeĕiĭoŏAĂGĞUŬEĔIĬOŎ', '°': 'aåuůAÅUŮ',
    '˛': 'aąeęiįuųoǫAĄEĘIĮUŲOǪ', '˙': 'zżcċeėgġZŻCĊEĖGĠIİ', '˝': 'oőuűOŐUŰ', '¸': 'cçsştţgģkķlļnņrŗCÇSŞTŢGĢKĶLĻNŅRŖ', '΄': 'αάεέηήιίοόυύωώϊΐϋΰΑΆΕΈΗΉΙΊΟΌΥΎΩΏ', '΅': 'ιΐυΰ'}
DEAD["'"] = DEAD['´'].replace('cć', 'cç').replace('CĆ', 'CÇ'); DEAD['"'] = DEAD['¨']
def row(s):
    out, i = [], 0
    while i < len(s):
        if s[i] == '@': out.append((s[i + 1], s[i + 1] != '@')); i += 2
        else: out.append((s[i], False)); i += 1
    return out
def more(s):
    d = {}
    for m in re.finditer(r'([0-9A-F]{2})(@(?=[^0-9A-F\s])(?!$)|)(.)', s): d[int(m[1], 16)] = (m[3], bool(m[2]))
    return d
dead = list(DEAD)
def code(t): return 0 if t is None or t[0] == NO else 0xE100 + dead.index(t[0]) if t[1] else ord(t[0])
def levels(l):
    a, b = row(l['base']), row(l['shift'])
    assert len(a) == len(b) and len(a) in (48, 49, 50), (l['name'], len(a), len(b))
    return a, b
if '--check' in sys.argv:
    import glob
    XK = {}
    for line in open('/usr/include/X11/keysymdef.h', errors='replace') if glob.glob('/usr/include/X11/keysymdef.h') else []:
        m = re.match(r'#define XK_(\w+)\s+0x\w+\s+/\*[ (]*U\+([0-9A-F]{4,6})', line)
        if m: XK.setdefault(m[1], chr(int(m[2], 16)))
    print(len(XK), 'keysyms', file=sys.stderr)
    D = {'dead_acute': '´', 'dead_grave': '`', 'dead_circumflex': '^', 'dead_diaeresis': '¨', 'dead_tilde': '~', 'dead_caron': 'ˇ', 'dead_breve': '˘', 'dead_abovering': '°', 'dead_ogonek': '˛', 'dead_abovedot': '˙', 'dead_doubleacute': '˝', 'dead_cedilla': '¸'}
    KEY = dict(zip(['TLDE'] + ['AE%02d' % i for i in range(1, 13)] + ['AD%02d' % i for i in range(1, 13)] + ['AC%02d' % i for i in range(1, 12)] + ['BKSL', 'LSGT'] + ['AB%02d' % i for i in range(1, 11)] + ['AB11', 'AE13'], range(50)))
    def section(f, v):
        t = re.sub(r'//.*', '', open('/usr/share/X11/xkb/symbols/' + f, errors='replace').read())
        for m in re.finditer(r'((?:\w+\s+)*)xkb_symbols\s+"([^"]+)"\s*\{', t):
            if v == m[2] or (not v and 'default' in m[1]):
                i, dep = m.end(), 1
                while dep: dep += {'{': 1, '}': -1}.get(t[i], 0); i += 1
                return t[m.end():i]
        return ''
    def load(spec, keys):
        m = re.match(r'([\w/]+)(?:\(([^)]*)\))?', spec); body = section(m[1], m[2])
        for x in re.finditer(r'include\s+"([^"]+)"|key\s*<(\w+)>\s*\{([^}]*)\}', body):
            if x[1]: load(x[1], keys)
            else:
                g = re.findall(r'\[([^\]]*)\]', re.sub(r'(type|symbols|actions)\[[^\]]*\]', '', x[3]))
                if g: keys[x[2]] = [s.strip() for s in g[0].split(',')]
        return keys
    def ch(s):
        if s in D: return (D[s], True)
        if re.fullmatch(r'U[0-9A-Fa-f]{4}', s): return (chr(int(s[1:], 16)), False)
        return (s, False) if len(s) == 1 else (XK.get(s, s), False)
    for l in L:
        ks, (a, b) = load(l['xkb'], load('latin' if l['xkb'] not in ('us',) else 'us', {})), levels(l)
        diff = []
        for k, i in KEY.items():
            if i >= len(a) or k not in ks: continue
            for lv, r in ((0, a), (1, b)):
                if len(ks[k]) > lv and ch(ks[k][lv])[0] != r[i][0]: diff.append('%02X%s %s/%s' % (SC[i], '+' if lv else '', r[i][0], ch(ks[k][lv])[0]))
                elif len(ks[k]) > lv and ch(ks[k][lv])[1] != r[i][1]: diff.append('%02X%s %s dead' % (SC[i], '+' if lv else '', r[i][0]))
        print('%-28s %s' % (l['name'], ', '.join(diff)))
    sys.exit()
print('/* generated by win32/nls/tools/gen_kbd.py; do not edit */')
print('#define KBD_KEYS %d' % len(SC))
print('static const u8 kbd_sc[KBD_KEYS] = {%s};' % ','.join(map(str, SC)))
print('/* a key pressed first, combined with the next letter (codes 0xE100 + index): what it is alone, then letter and result in turn */')
print('static const struct { u16 alone; const u16 *pairs; } kbd_dead[] = {')
for d in dead: print('  { %d, (const u16[]){%s,0} },' % (ord(d), ','.join(str(ord(c)) for c in DEAD[d])))
print('};\n#define KBD_NDEAD %d' % len(dead))
print('/* two characters from one key: 0xE010 ... (Arabic lam with an alef) */\nstatic const u16 kbd_pair[][2] = {{0x644,0x627},{0x644,0x625},{0x644,0x623},{0x644,0x622}};')
rows, vks = [], []
print('static const struct { u32 klid; const char *name; u8 altgr, caps, rtl; u16 dec; u16 key[4][KBD_KEYS]; const u8 *vk; } kbd_lay[] = {      /* caps: 0 letters, 1 all keys of the digits row too, 2 also those with a digit above */')
for l in L:
    a, b = levels(l)
    lv = [[code(t) for t in a], [code(t) for t in b], [code(more(l['altgr']).get(s)) for s in SC], [code(more(l['shaltgr']).get(s)) for s in SC]]
    lv = [x + [0] * (len(SC) - len(x)) for x in lv]
    vk = {}
    for i, s in enumerate(SC[:48]):                     # a Latin letter is the virtual key of its letter
        c = a[i][0].upper() if a[i][0] != 'ı' else 'I'
        if len(c) == 1 and 'A' <= c <= 'Z' and not a[i][1]: vk[s] = ord(c)
    if l['klid'] in (0x408, 0x419, 0x422, 0x401, 0x40D): vk = {}
    for t in l['vk'].split(): vk[int(t[:2], 16)] = int(t[2:], 16)
    print('  { 0x%X, "%s", %d, %d, %d, %d, {%s},\n    (const u8[]){%s0} },' % (l['klid'], l['name'], bool(l['altgr']), l['caps'], l['rtl'], ord(l['dec']), ','.join('{' + ','.join(map(str, x)).replace(',0' * 8, ',0' * 8) + '}' for x in lv), ''.join('%d,%d,' % kv for kv in sorted(vk.items()))))
print('};')
