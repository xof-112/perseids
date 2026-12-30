#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""3F4-Gestaltung (wie Collagé und das 3F4-Lab Workbook) für die Plug-in-Handbücher.

Der Generator des Handbuchs baut die Seite in der schlichten Kartenform (article.patch-card,
nav.toc …); convert() macht daraus die fertige Seite: feste Inhaltsleiste, dunkle Ansicht ab Werk,
helle E-Book-Ansicht per Knopf, Taste E oder #ebook, Vorlesen je Kapitel. CSS und Script liegen in
3f4/ und stammen aus xof-112/collage (docs/build/3f4), dort zuerst ändern; zusatz.css gehört hierher.

  python3 stil_3f4.py QUELLE.html ZIEL.html     oder   from stil_3f4 import convert
"""
import html, pathlib, re, sys

HERE = pathlib.Path(__file__).parent / '3f4'
part = lambda n: (HERE / n).read_text(encoding='utf-8').strip()
READER = ('<div class="reader" data-reader hidden><button type="button" class="rd-play">▶ Vorlesen</button>'
          '<button type="button" class="rd-stop">■ Stopp</button><label>Tempo <select class="rd-rate"></select></label>'
          '<span class="rs" aria-live="polite"></span></div>')


def one(s, pat, rep):
    s, n = re.subn(pat, rep, s, flags=re.S)
    assert n == 1, (pat, n)
    return s


def figures(b):
    """Bilder in Absätzen (Perseids) werden Abbildungen mit ihrem Alternativtext als Unterschrift."""
    def fig(m):
        out = []
        for img in re.findall(r'<img[^>]*>', m[0]):
            style = re.search(r'style="([^"]*)"', img)
            style = style[1] if style else ''
            wide = re.search(r'max-width:(\d+)px', style)
            cls = 'scr' if not wide else ('panel breit' if int(wide[1]) > 520 else 'panel')
            alt = re.search(r'alt="([^"]*)"', img)[1]
            out.append('<figure class="%s">%s<figcaption>%s</figcaption></figure>' % (cls, re.sub(r'\s*style="[^"]*"', '', img), alt))
        return out[0] if len(out) == 1 else '<div class="scr-grid">%s</div>' % ''.join(out)
    return re.sub(r'<p>(?:\s*<img[^>]*>)+\s*</p>', fig, b)


def convert(s, slug, title, search):
    b = s[s.index('<header>'):s.rindex('</footer>') + 9]
    b = re.sub(r'<(style|script)\b.*?</\1>\s*', '', b, flags=re.S)
    b = b.replace('<header>', '<header class="cover" id="start">', 1)
    b = one(b, r'<span class="chip chip-now">(.*?)</span>\s*</header>', r'<p class="status">\1</p>\n</header>')
    # Inhaltsverzeichnis und Inhaltsleiste
    nav = re.search(r'<nav id="inhalt".*?</nav>', b, re.S)[0]
    entry = r'<a class="tl" href="(#[^"]+)"><span class="tn">(\d+)</span><span class="tt">(.*?)</span></a>'
    side = ['<a href="#start">Titel</a>', '<a href="#inhalt">Inhaltsverzeichnis</a>']
    for m in re.finditer(r'<p class="toc-grp">(.*?)</p>|' + entry, nav):
        side.append('<p class="grp">%s</p>' % m[1] if m[1] else '<a href="%s">%s %s</a>' % (m[2], m[3], m[4]))
    toc = one(nav, r'<nav id="inhalt"[^>]*>\s*<p class="eyebrow">Inhalt</p>', '').replace('</nav>', '')
    toc = toc.replace('class="toc-grp"', 'class="tg"').replace('<ol>', '<ol class="tl">').replace('<a class="sl" ', '<a ')
    toc = re.sub(entry, r'<a href="\1"><span class="ti">\2</span><span>\3</span></a>', toc)
    b = b.replace(nav, '<section class="part" id="inhalt">\n<div class="part-h"><span class="pn">Inhalt</span><h2>Inhaltsverzeichnis</h2></div>\n'
                       '<div class="tocgrid">%s</div>\n</section>' % toc)
    # Kapitel: Karten werden Abschnitte
    b = one(b, r'\n<section>\s*(?=<article)', '\n')
    b = one(b, r'(</article>(?:\s*<!-- appendix:end -->)?)\s*</section>(?=\s*<footer)', r'\1\n')
    chapters = [m.group(1, 2) for m in re.finditer(entry, nav)]
    b, n = re.subn(r'<article class="patch-card" id="([^"]+)">\s*<div class="ph"><div class="num">(\d+)</div><div class="ph-main"><h2>(.*?)</h2></div></div>\s*<div class="pb">',
                   lambda m: '<section class="part chapter" id="%s">\n<div class="part-h"><span class="pn">Kapitel %s</span><h2>%s</h2></div>\n%s\n' % (m[1], m[2], m[3], READER), b)
    b, e = re.subn(r'</div>\s*</article>', '\n</section>', b)
    got = re.findall(r'<section class="part chapter" id="([^"]+)">\n<div class="part-h"><span class="pn">Kapitel (\d+)', b)
    assert n == e and [('#' + i, k) for i, k in got] == chapters, ('Kapitel und Inhaltsverzeichnis passen nicht', got, chapters)
    b = b.replace('class="backtop" href="#inhalt">↑ zum Inhalt', 'class="toc-back" href="#inhalt">↑ zum Inhaltsverzeichnis')
    b = b.replace('class="box-local"', 'class="box-c"').replace(' class="lst"', '')
    b = re.sub(r'<p class="note"[^>]*>', '<p class="klein">', b)
    # Abbildungen
    b = figures(b)
    b = re.sub(r'<figure class="scr">(<img[^>]*?) style="max-width:\d+px"', r'<figure class="panel breit">\1', b)
    b = re.sub(r'(<figure[^>]*><img[^>]*?) style="max-width:\d+px"', r'\1', b)
    b = re.sub(r'(<figure[^>]*>)(<svg.*?</svg>)', r'\1<div class="sv">\2</div>', b, flags=re.S)
    b = re.sub(r'(<!-- shapes:start -->\s*)(<svg)(.*?</svg>)', r'\1<figure><div class="sv">\2\3</div></figure>', b, flags=re.S)
    left = set(re.findall(r'class="(patch-card|pb|ph|num|backtop|chip[^"]*|toc|wrap|lst)"', b))
    assert not left, left
    js = part('handbuch.js').replace('collage-read-', slug + '-read-')
    block = lambda k, v: '<!-- 3f4:%s -->\n%s\n<!-- /3f4:%s -->' % (k, v, k)
    return ('<!DOCTYPE html>\n<html lang="de">\n<head>\n<meta charset="utf-8">\n<title>%s</title>\n<meta name="claude:search" content="%s">\n'
            '<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">\n<meta name="color-scheme" content="dark">\n%s\n%s\n</head>\n<body>\n'
            '<div class="shell">\n<aside class="side">\n<details open id="tocbox">\n<summary>Inhalt</summary>\n<nav aria-label="Inhalt">\n%s\n</nav>\n</details>\n</aside>\n'
            '<main>\n%s\n</main>\n</div>\n%s\n</body>\n</html>\n'
            % (html.escape(title), html.escape(search),
               block('css', '<style id="css-3f4">\n%s\n%s\n</style>' % (part('handbuch.css'), part('zusatz.css'))),
               block('ebook', '<style id="xof-ebook-theme">\n%s\n</style>\n%s' % (part('ebook.css'), part('ebook-toggle.html'))),
               '\n'.join(side), b, block('js', '<script id="js-3f4">\n%s\n</script>' % js)))


def from_page(s):
    """convert() mit Titel, Kürzel und Beschreibung aus der Seite selbst."""
    text = lambda pat: re.sub(r'<[^>]+>', '', html.unescape(re.search(pat, s, re.S)[1])).strip()
    title = text(r'<h1>(.*?)</h1>')
    slug = re.sub(r'[^a-z]+', '-', title.split(' –')[0].lower()).strip('-')
    return convert(s, slug, title, 'Deutsches Handbuch. ' + text(r'<p class="lede">(.*?)</p>'))


if __name__ == '__main__':
    src, out = map(pathlib.Path, sys.argv[1:3])
    out.write_text(from_page(src.read_text(encoding='utf-8')), encoding='utf-8')
    print('%s: 3F4-Gestaltung' % out)
