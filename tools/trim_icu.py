#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Trim ICU's icudtl.dat (10.2 MB) down to what a desktop GUI kernel needs, by
rewriting the package's table of contents. Pure Python - no ICU tools: the
.dat container is a header + a name-sorted TOC + blobs, and each blob is kept
byte for byte.

    python tools/trim_icu.py <in.dat> <out.dat> [--preset web|gui|full] [--locales a,b,c]
    python tools/trim_icu.py <in.dat> --list

Container (ICU 54, common/ucmndata.c): header (headerSize bytes; the
copyright text lives there), then UDataOffsetTOC { uint32 count; entry[] {
uint32 nameOffset; uint32 dataOffset } } with offsets relative to the TOC
start and entries sorted by name (the lookup binary-searches after the
common "icudt54l/" prefix). Dropping an item is safe: a lookup miss makes
ICU fall back along the locale chain (fr_CA -> fr -> root) or to defaults.

Presets
  web  (~6 MB)  third-party pages: all legacy charset converters (Blink
       decodes GBK / Big5 / Shift_JIS / EUC-KR through ICU), the 2 MB
       Chinese/Japanese line-break dictionary (cjdict), pinyin / Japanese /
       Korean collation, and the locale bundles for the languages below.
  gui  (~1.5 MB)  the app's own UTF-8 pages: none of the above - text in
       legacy encodings renders as mojibake, CJK lines may break inside a
       phrase, localeCompare / Intl.Collator fall back to the root order.
  full (10.2 MB)  copy.
Both keep all Unicode property data, IDNA (uts46), normalisation and the
global tables (time zones, plurals, likely subtags, numbering systems).
"""
import argparse
import os
import re
import struct
import sys

PACK = 'icudt54l/'

# languages whose bundles (locales/curr/lang/region/unit/zone/coll) stay
LANGS_WEB = set('''root en en_US en_GB en_AU en_CA en_NZ en_ZA en_001 en_150
zh zh_CN zh_TW zh_HK zh_SG zh_Hans zh_Hans_CN zh_Hans_SG zh_Hant zh_Hant_HK zh_Hant_TW
ja ja_JP ko ko_KR de de_AT de_CH fr fr_CA fr_CH es es_419 es_ES es_MX es_US es_AR
it it_CH pt pt_BR pt_PT ru nl nl_BE sv da fi nb no nn pl tr th vi id in ms cs el he iw ar hi'''.split())
LANGS_GUI = set('''root en en_US en_GB en_AU en_CA en_001
zh zh_CN zh_TW zh_HK zh_SG zh_Hans zh_Hans_CN zh_Hans_SG zh_Hant zh_Hant_HK zh_Hant_TW
ja ja_JP ko ko_KR de de_AT de_CH fr fr_CA fr_CH es es_ES es_MX es_419 it pt pt_BR pt_PT ru'''.split())

# top-level items that are not per-locale bundles: always kept
KEEP_TOP = re.compile(r'^(root|icustd|icuver|res_index|metadata|pool|supplementalData|likelySubtags|plurals|numberingSystems|dayPeriods|genderList|keyTypeData|postalCodeData|currencyNumericCodes|zoneinfo64|metaZones|timezoneTypes|windowsZones)\.res$')
# groups holding per-language bundles (<group>/<lang>.res)
LOCALE_GROUPS = ('curr', 'lang', 'region', 'unit', 'zone', 'coll', 'brkitr')
# ICU services neither Blink nor V8 use (lang/region/unit bundles, spoof check,
# Thai/Lao/Khmer/Burmese word dictionaries)
DROP_ALWAYS = re.compile(r'^(lang|region|unit)/(?!root\.res$)|^confusables\.cfu$|^brkitr/(thai|lao|khmer|burmese)dict\.dict$')


def lang_of(name):
    """'curr/zh_CN.res' -> 'zh_CN'; 'brkitr/en.res' -> 'en'; 'en.res' -> 'en'"""
    base = name.rsplit('/', 1)[-1]
    return base[:-4] if base.endswith('.res') else base


def make_keep(preset, langs):
    def keep(name):
        if DROP_ALWAYS.search(name):
            return False
        if name.endswith('.cnv'):
            return preset == 'web'
        if name.endswith('.dict'):
            return preset == 'web' and name == 'brkitr/cjdict.dict'
        group = name.split('/', 1)[0] if '/' in name else ''
        if group == 'coll':
            # tailored collations: pinyin / Japanese / Korean ...; root is the UCA base
            return name == 'coll/ucadata.icu' or name == 'coll/root.res' or (
                preset == 'web' and name.endswith('.res') and lang_of(name) in langs)
        if group == 'brkitr' and name.endswith('.brk') and '_' in name:
            return lang_of(name) in langs  # line_fi.brk, sent_el.brk
        if group in LOCALE_GROUPS:
            return not name.endswith('.res') or lang_of(name) in langs or name == 'brkitr/root.res'
        if name.endswith('.res'):
            return bool(KEEP_TOP.match(name)) or lang_of(name) in langs
        return True  # .icu / .nrm
    return keep


def parse(data):
    header_size = struct.unpack_from('<H', data, 0)[0]
    assert data[2:4] == b'\xda\x27', 'not an ICU data file (bad magic)'
    count = struct.unpack_from('<I', data, header_size)[0]
    toc = []
    for i in range(count):
        name_off, data_off = struct.unpack_from('<II', data, header_size + 4 + i * 8)
        start = header_size + name_off
        name = data[start:data.index(b'\0', start)].decode('latin1')
        assert name.startswith(PACK), name
        toc.append((name[len(PACK):], data_off))
    assert [n for n, _ in toc] == sorted(n for n, _ in toc), 'TOC not sorted'
    by_off = sorted(toc, key=lambda e: e[1])
    blobs = {}
    for i, (name, off) in enumerate(by_off):
        end = by_off[i + 1][1] if i + 1 < len(by_off) else len(data) - header_size
        blobs[name] = data[header_size + off:header_size + end]
    return header_size, [n for n, _ in toc], blobs


def build(header, names, blobs):
    names = sorted(names)
    name_off, name_bytes, pos = {}, bytearray(), 4 + 8 * len(names)
    for n in names:
        name_off[n] = pos
        b = (PACK + n).encode('latin1') + b'\0'
        name_bytes += b
        pos += len(b)
    data_start = (pos + 15) & ~15
    offsets, pos = {}, data_start
    for n in names:
        offsets[n] = pos
        pos = (pos + len(blobs[n]) + 15) & ~15
    out = bytearray(struct.pack('<I', len(names)))
    for n in names:
        out += struct.pack('<II', name_off[n], offsets[n])
    out += name_bytes
    out += b'\0' * (data_start - len(out))
    for n in names:
        out += blobs[n]
        out += b'\0' * (-len(out) % 16)
    return header + bytes(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst', nargs='?')
    ap.add_argument('--preset', choices=['web', 'gui', 'full'], default='web')
    ap.add_argument('--list', action='store_true', help='list the items with sizes')
    ap.add_argument('--locales', help='extra languages to keep (comma separated)')
    args = ap.parse_args()

    data = open(args.src, 'rb').read()
    header, names, blobs = parse(data)
    if args.list:
        for n in sorted(names, key=lambda n: -len(blobs[n])):
            print('%9d  %s' % (len(blobs[n]), n))
        return 0
    if not args.dst:
        ap.error('dst required')
    langs = set(LANGS_WEB if args.preset == 'web' else LANGS_GUI)
    if args.locales:
        langs.update(l.strip() for l in args.locales.split(',') if l.strip())
    keep = make_keep(args.preset, langs)
    kept = [n for n in names if args.preset == 'full' or keep(n)]
    out = build(data[:header], kept, blobs)
    _, names2, blobs2 = parse(out)  # verify: same items, byte for byte, valid headers
    assert names2 == sorted(kept)
    for n in names2:
        assert blobs2[n] == blobs[n], n
        if n.endswith(('.res', '.brk', '.dict', '.icu', '.nrm', '.cnv')):
            assert blobs2[n][2:4] == b'\xda\x27', 'bad item header: ' + n
    with open(args.dst, 'wb') as f:
        f.write(out)
    print('%s: %d items (%d dropped), %.2f MB -> %.2f MB  [preset %s]' % (
        os.path.basename(args.dst), len(kept), len(names) - len(kept), len(data) / 1e6, len(out) / 1e6, args.preset))
    return 0


if __name__ == '__main__':
    sys.exit(main())
