"""Draws docs/images/everyday-{light,dark}.svg: Scheat next to the best other program."""

THEMES = {
    "light": {"surface": "#ffffff", "ink": "#191919", "soft": "#666666", "grid": "#e6e6e6", "scheat": "#257de0", "other": "#b3b3b3"},
    "dark": {"surface": "#191919", "ink": "#efefef", "soft": "#9c9c9c", "grid": "#333333", "scheat": "#338ced", "other": "#6e6e6e"},
}
FONT = "font-family=\"-apple-system,'Segoe UI',Helvetica,Arial,sans-serif\""

def bar(x, y, w, h, fill):
    r = min(4, w)
    return f'<path d="M{x} {y}h{w - r:.1f}a{r} {r} 0 0 1 {r} {r}v{h - 2 * r}a{r} {r} 0 0 1 -{r} {r}h-{w - r:.1f}z" fill="{fill}"/>'

def draw(rows, path, title, note, names):
    """rows: (label, others' best %, Scheat's %)"""
    left, right, top, band, h = 204, 60, 96, 46, 14
    width, height = 760, top + band * len(rows) + 46
    scale = (width - left - right) / 100
    for theme, c in THEMES.items():
        o = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}" role="img" aria-label="{title}">',
             f'<rect width="{width}" height="{height}" rx="8" fill="{c["surface"]}"/>',
             f'<text x="24" y="34" {FONT} font-size="17" font-weight="600" fill="{c["ink"]}">{title}</text>',
             f'<text x="24" y="54" {FONT} font-size="12.5" fill="{c["soft"]}">{note}</text>']
        x = 24
        for key, name in (("scheat", names[0]), ("other", names[1])):
            o.append(f'<rect x="{x}" y="68" width="10" height="10" rx="2" fill="{c[key]}"/><text x="{x + 16}" y="77" {FONT} font-size="12.5" fill="{c["ink"]}">{name}</text>')
            x += 32 + 6.6 * len(name)
        bottom = top + band * len(rows)
        for t in (0, 25, 50, 75, 100):
            gx = left + t * scale
            o.append(f'<path d="M{gx:.1f} {top - 4}V{bottom}" stroke="{c["grid"]}" stroke-width="1"/><text x="{gx:.1f}" y="{bottom + 18}" text-anchor="middle" {FONT} font-size="11.5" fill="{c["soft"]}">{t} %</text>')
        for i, (label, other, ours) in enumerate(rows):
            y = top + band * i + (band - 2 * h - 2) / 2
            o.append(f'<text x="{left - 12}" y="{y + h + 5}" text-anchor="end" {FONT} font-size="13" fill="{c["ink"]}">{label}</text>')
            for k, (v, key, weight) in enumerate(((ours, "scheat", 600), (other, "other", 400))):
                yy = y + k * (h + 2)
                o.append(bar(left, yy, max(2, v * scale), h, c[key]))
                o.append(f'<text x="{left + v * scale + 7:.1f}" y="{yy + 11.5}" {FONT} font-size="11.5" font-weight="{weight}" stroke="{c["surface"]}" stroke-width="4" paint-order="stroke" fill="{c["ink"] if k == 0 else c["soft"]}">{v:.0f}</text>')
        o.append("</svg>")
        (path / f"everyday-{theme}.svg").write_text("\n".join(o) + "\n")
