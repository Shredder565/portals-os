#!/usr/bin/env python3
"""gen_tz.py > ../tzdata.inc - the time zones of Portals under their Windows names.

Sources (on the build machine; run by hand when the data changes, the result is in the repository):
  * the rules: the IANA time zone database (public domain), Debian's tzdata package, /usr/share/zoneinfo;
  * which IANA zones a Windows name stands for: Unicode CLDR's windowsZones, from ICU's data in Debian's tzdata-icu
    package (Unicode License v3, see ../LICENSE-UNICODE.txt), read with ICU's derb.
The display names are ours: the UTC offset and up to three cities out of the IANA zone names.

A Windows zone has, for each year, one pair of rules "the n-th weekday of a month at h:mm". Every year from FIRST to LAST is
worked out from the IANA zone's real changes; equal years are joined. Years with more than two changes keep the two that
begin and end the longest summer time (Morocco, Egypt 2010 and 2014)."""
import datetime as dt, glob, os, re, subprocess, sys, tempfile, zoneinfo
FIRST, LAST = 1970, 2037
UTC = dt.timezone.utc
icu = sorted(glob.glob('/usr/share/zoneinfo-icu/*/le/windowsZones.res'))[-1]
with tempfile.TemporaryDirectory() as d:
    subprocess.run(['derb', '-s', os.path.dirname(icu), '-d', d, 'windowsZones'], check=True, stdout=subprocess.DEVNULL)
    text = open(d + '/windowsZones.txt', encoding='utf-8-sig').read()
zones, cur = {}, None
for l in text.split('\n'):
    m = re.match(r'\s+(\S.*?)\{\s*$', l)
    if m and m[1] not in ('mapTimezones', 'windowsZones'): cur = zones.setdefault(m[1].strip('"'), {}); continue
    m = re.match(r'\s+(\w+)\s*\{\s*"([^"]*)"\s*\}', l)
    if m and cur is not None: cur[m[1]] = m[2].split()

def off(z, t): return int(t.astimezone(z).utcoffset().total_seconds() // 60)
def changes(z, year):
    """[(utc time, minutes before, minutes after)] of a year in the zone's own standard time"""
    a, b, r = dt.datetime(year, 1, 1, tzinfo=UTC), dt.datetime(year + 1, 1, 1, tzinfo=UTC), []
    t, o = a, off(z, a)
    while t < b:
        n = min(t + dt.timedelta(days=7), b)
        if off(z, n) != o:
            lo, hi = t, n
            while hi - lo > dt.timedelta(minutes=1):
                m = lo + (hi - lo) / 2
                m = m.replace(second=0, microsecond=0)
                if m <= lo: break
                if off(z, m) == o: lo = m
                else: hi = m
            r.append((hi, o, off(z, hi)))
            o, t = off(z, hi), hi
        else: t = n
    return r
def last_day(y, m): return ((dt.date(y + m // 12, m % 12 + 1, 1)) - dt.timedelta(days=1)).day
def when(t, before):
    """(month, weekday, n, minute of the day) of a change, in the time that was valid before it"""
    l = t + dt.timedelta(minutes=before)
    l = dt.datetime(l.year, l.month, l.day, l.hour, l.minute)
    return l, l.month, (l.weekday() + 1) % 7, l.day, l.hour * 60 + l.minute
def rule(evs):
    """the same rule for several years: evs = [(year, (l, month, dow, day, minute))]: week 1..5, or None"""
    ns = [set() for _ in evs]
    for s, (y, (l, m, w, d, mi)) in zip(ns, evs):
        s.add((d - 1) // 7 + 1)
        if d + 7 > last_day(y, m): s.add(5)
    both = set.intersection(*ns)
    return max(both) if both else None
def year_info(z, y):
    c = changes(z, y)
    if not c: o = off(z, dt.datetime(y, 6, 1, tzinfo=UTC)); return (o, o, None, None)
    if len(c) == 1:                                   # one change: the other one is "1 January, 0:00"
        t, a, b = c[0]
        jan = (dt.datetime(y, 1, 1), 1, (dt.date(y, 1, 1).weekday() + 1) % 7, 1, 0)
        if a < b: return (a, b, when(t, a), jan)      # standard time first, then "summer" to the end of the year
        return (b, a, jan, when(t, a))
    best = None                                       # the longest stretch of the greater offset
    std = min(min(a, b) for _, a, b in c)
    for i, (t, a, b) in enumerate(c):
        if b <= a: continue
        nx = next(((t2, a2, b2) for t2, a2, b2 in c[i + 1:] if b2 < a2), None)
        if nx: k = (nx[0] - t, (a, b, when(t, a), when(nx[0], nx[1])))
        else:                                         # it goes on into the next year (the southern half of the world)
            e = next((x for x in c if x[2] < x[1]), None)
            if not e: continue
            k = (dt.timedelta(days=365) - (t - e[0]), (a, b, when(t, a), when(e[0], e[1])))
        if best is None or k[0] > best[0]: best = k
    if not best: o = off(z, dt.datetime(y, 6, 1, tzinfo=UTC)); return (o, o, None, None)
    return best[1]
def runs(z):
    """[(first year, std offset, dst offset, dst rule, std rule)]"""
    out, group = [], []
    def flush():
        if not group: return
        s, d, a, b = group[0][1]
        r = lambda k: None if group[0][1][k] is None else (group[0][1][k][1], group[0][1][k][2], rule([(y, i[k]) for y, i in group]), group[0][1][k][4])
        out.append((group[0][0], s, d, r(2), r(3)))
    for y in range(FIRST, LAST + 1):
        i = year_info(z, y)
        def fits():
            g = group[0][1]
            if (g[0], g[1]) != (i[0], i[1]) or (g[2] is None) != (i[2] is None): return False
            for k in (2, 3):
                if g[k] is None: continue
                if (g[k][1], g[k][2], g[k][4]) != (i[k][1], i[k][2], i[k][4]): return False
                if rule([(yy, ii[k]) for yy, ii in group] + [(y, i[k])]) is None: return False
            return True
        if group and not fits(): flush(); group = []
        group.append((y, i))
    flush()
    return out
def city(n): return n.split('/')[-1].replace('_', ' ')
def hm(m): return '%s%02d:%02d' % ('-' if m < 0 else '+', abs(m) // 60, abs(m) % 60)
def cities(name, terr):
    main = terr['001'][0]
    pop = {'W. Europe Standard Time': ['Berlin', 'Rome', 'Vienna'], 'Romance Standard Time': ['Paris', 'Madrid', 'Brussels'], 'Central Europe Standard Time': ['Budapest', 'Prague', 'Belgrade'],
           'Central European Standard Time': ['Warsaw', 'Sarajevo', 'Zagreb'], 'GMT Standard Time': ['London', 'Dublin', 'Lisbon'], 'FLE Standard Time': ['Kyiv', 'Helsinki', 'Riga'],
           'GTB Standard Time': ['Bucharest', 'Athens'], 'China Standard Time': ['Shanghai', 'Hong Kong'], 'India Standard Time': ['Kolkata', 'Delhi', 'Mumbai'], 'Tokyo Standard Time': ['Tokyo', 'Osaka'],
           'Israel Standard Time': ['Jerusalem', 'Tel Aviv'], 'AUS Eastern Standard Time': ['Sydney', 'Melbourne'], 'E. South America Standard Time': ['São Paulo', 'Rio de Janeiro'],
           'Eastern Standard Time': ['New York', 'Toronto'], 'Pacific Standard Time': ['Los Angeles', 'Vancouver'], 'Central Standard Time': ['Chicago', 'Winnipeg'], 'Mountain Standard Time': ['Denver', 'Edmonton'],
           'Russian Standard Time': ['Moscow', 'St. Petersburg'], 'SE Asia Standard Time': ['Bangkok', 'Hanoi', 'Jakarta']}
    return ', '.join(pop.get(name) or [city(main).replace('GMT', 'UTC')])
def enc(r): return '{0,0,0,0}' if r is None else '{%d,%d,%d,%d}' % (r[0], r[1], r[2], r[3])

out, iana, nr = [], [], 0
R = ['static const tz_run tz_runs[] = {']
order = []
for name, terr in zones.items():
    z = zoneinfo.ZoneInfo(terr['001'][0])
    rs = runs(z)
    order.append((rs[-1][1], name, terr, rs))
order.sort(key=lambda x: (x[0], x[1] != 'UTC', x[1]))
Z = ['static const tz_zone tz_zones[] = {']
for std, name, terr, rs in order:
    dlt = name.replace('Standard Time', 'Daylight Time') if 'Standard' in name else name
    label = '(UTC%s) %s' % (hm(std) if name != 'UTC' else '', 'Coordinated Universal Time' if name == 'UTC' else cities(name, terr))
    Z.append('    { "%s", "%s", "%s", %d, %d },' % (name, label.replace('"', ''), terr['001'][0], nr, len(rs)))
    for y, s, d, a, b in rs: R.append('    { %d, %d, %d, %s, %s },' % (y, -s, d - s, enc(a), enc(b)))
    nr += len(rs)
    for t, l in terr.items():
        if t != '001': iana += [(i, len(Z) - 2) for i in l]
R.append('};'); Z.append('};')
iana = sorted(set(iana))
v = subprocess.run(['dpkg-query', '-W', '-f', '${Version}', 'tzdata'], capture_output=True, text=True).stdout
print('/* generated by win32/nls/tools/gen_tz.py from the IANA time zone database (Debian tzdata %s, public domain) and CLDR\'s\n * windowsZones (Unicode License v3: LICENSE-UNICODE.txt). Do not edit. %d zones, %d runs of years, %d IANA names */' % (v, len(order), nr, len(iana)))
print('#define TZ_FIRST_YEAR %d\n#define TZ_LAST_YEAR %d' % (FIRST, LAST))
print('\n'.join(R)); print('\n'.join(Z))
print('#ifdef TZ_WANT_IANA\nstatic const struct { const char *iana; short zone; } tz_iana[] = {')
print('\n'.join('    { "%s", %d },' % x for x in iana)); print('};\n#endif')
