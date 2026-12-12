//! Bake stats regions and the player's sparse ring and glyph tables.
use ab_glyph::{Font, FontRef, OutlineCurve, OutlinedGlyph, Point, ScaleFont, VariableFont, point};
use anyhow::{Context, Result, bail, ensure};
use chrono::{FixedOffset, TimeZone};
use image::{Rgb, RgbImage, imageops};
use serde_json::Value;
use std::{
    collections::{BTreeSet, HashMap},
    fs::{self, File},
    io::{BufWriter, Write},
    path::Path,
};

type Color = Rgb<u8>;
type XY = [i32; 2];
type Ring = (i32, i32, f64, f64);
fn string(v: &Value) -> Result<&str> {
    v.as_str().context("expected string")
}
fn xy(v: &Value) -> Result<XY> {
    Ok(serde_json::from_value(v.clone())?)
}
pub(crate) fn color(v: &Value) -> Result<Color> {
    let s = string(v)?.trim_start_matches('#');
    ensure!(
        s.len() == 6 && s.bytes().all(|b| b.is_ascii_hexdigit()),
        "colour {s:?} is not #rrggbb"
    );
    let [_, r, g, b] = u32::from_str_radix(s, 16)?.to_be_bytes();
    Ok(Rgb([r, g, b]))
}

struct Face<'a> {
    font: FontRef<'a>,
    scale: f32,
    angle: f64,
    tabular: bool,
}
impl Face<'_> {
    fn scaled(&self) -> impl ScaleFont<&FontRef<'_>> {
        self.font.as_scaled(self.scale)
    }
    fn turn(&self, x: f32, y: f32) -> Point {
        let (s, c) = self.angle.to_radians().sin_cos();
        point(x * c as f32 + y * s as f32, y * c as f32 - x * s as f32)
    }
    // Rotate curves about the baseline origin, before antialiasing. Font
    // coordinates point up, whereas the framebuffer's y axis points down.
    fn outline(&self, ch: char, pos: Point) -> Result<Option<OutlinedGlyph>> {
        let f = self.scaled();
        let id = f.glyph_id(ch);
        ensure!(
            id.0 != 0 || ch.is_whitespace(),
            "font lacks glyphs for {ch:?}"
        );
        let Some(mut o) = self.font.outline(id) else {
            return Ok(None);
        };
        if self.angle != 0.0 {
            let mut min = point(f32::INFINITY, f32::NEG_INFINITY);
            let mut max = point(f32::NEG_INFINITY, f32::INFINITY);
            let mut rotate = |p: &mut Point| {
                *p = self.turn(p.x, -p.y);
                p.y = -p.y;
                min.x = min.x.min(p.x);
                min.y = min.y.max(p.y);
                max.x = max.x.max(p.x);
                max.y = max.y.min(p.y);
            };
            for curve in &mut o.curves {
                match curve {
                    OutlineCurve::Line(a, b) => [a, b].into_iter().for_each(&mut rotate),
                    OutlineCurve::Quad(a, b, c) => [a, b, c].into_iter().for_each(&mut rotate),
                    OutlineCurve::Cubic(a, b, c, d) => {
                        [a, b, c, d].into_iter().for_each(&mut rotate)
                    }
                };
            }
            o.bounds = ab_glyph::Rect { min, max };
        }
        let glyph = OutlinedGlyph::new(
            id.with_scale_and_position(self.scale, pos),
            o,
            f.scale_factor(),
        );
        let b = glyph.px_bounds();
        ensure!(
            b.width() * b.height() <= 2400. * 2400.,
            "glyph {ch:?} too large"
        );
        Ok((b.width() > 0. && b.height() > 0.).then_some(glyph))
    }

    fn draw(&self, img: &mut RgbImage, item: &Value, ink: Color) -> Result<()> {
        let f = self.scaled();
        let text = string(&item["text"])?;
        let [x, y] = xy(&item["at"])?;
        let mut pen = 0.;
        let mut prev = None;
        let mut positions = Vec::new();
        for ch in text.chars() {
            let id = f.glyph_id(ch);
            if let Some(last) = prev {
                pen += f.kern(last, id)
            }
            positions.push((ch, pen));
            pen += f.h_advance(id);
            prev = Some(id);
        }
        let [h, v] = item["anchor"].as_str().unwrap_or("la").as_bytes() else {
            bail!("bad text anchor")
        };
        let left = match h {
            b'l' => 0.,
            b'm' => -pen / 2.,
            b'r' => -pen,
            _ => bail!("bad horizontal anchor"),
        };
        let baseline = match v {
            b'a' => f.ascent().ceil(),
            b'm' => (f.ascent() + f.descent()) / 2.,
            b's' => 0.,
            _ => bail!("bad vertical anchor"),
        };
        for (ch, p) in positions {
            if let Some(g) = self.outline(ch, self.turn(left + p, baseline))? {
                let origin = g.px_bounds().min;
                g.draw(|i, j, a| {
                    if let Some(bg) = img.get_pixel_mut_checked(
                        (x + origin.x as i32 + i as i32) as u32,
                        (y + origin.y as i32 + j as i32) as u32,
                    ) {
                        for (d, s) in bg.0.iter_mut().zip(ink.0) {
                            *d = (*d as f32 + (s as f32 - *d as f32) * a.min(1.)).round() as u8;
                        }
                    }
                });
            }
        }
        Ok(())
    }

    fn encode(&self, out: &mut impl Write, id: u8, chars: BTreeSet<char>) -> Result<()> {
        let f = self.scaled();
        out.write_all(&[id | if self.angle != 0. { 128 } else { 0 }])?;
        for v in [
            f.ascent().ceil() as i16,
            (-f.descent()).ceil() as i16,
            i16::try_from(chars.len())?,
        ] {
            out.write_all(&v.to_le_bytes())?
        }
        if self.angle != 0. {
            let (s, c) = self.angle.to_radians().sin_cos();
            for v in [c, s] {
                out.write_all(&((v * 16384.).round_ties_even() as i16).to_le_bytes())?
            }
        }
        let advance = |ch| f.h_advance(f.glyph_id(ch)).round_ties_even() as i16;
        let tab = ('0'..='9').map(advance).max().unwrap_or(0);
        let mut alpha = Vec::new();
        let mut runs = Vec::new();
        for ch in chars {
            let mut adv = advance(ch);
            let (mut x, y, w, h) = if let Some(g) = self.outline(ch, point(0., 0.))? {
                let b = g.px_bounds();
                let (w, h) = (b.width() as usize, b.height() as usize);
                alpha.clear();
                alpha.resize(w * h, 0);
                g.draw(|i, j, a| alpha[j as usize * w + i as usize] = (255. * a).round() as u8);
                for row in alpha.chunks_exact(w) {
                    alpha_runs(row, &mut runs)
                }
                (b.min.x as i16, b.min.y as i16, w as i16, h as i16)
            } else {
                (0, 0, 0, 0)
            };
            if self.tabular && ch.is_ascii_digit() {
                x += (tab - adv) / 2;
                adv = tab;
            }
            out.write_all(&(ch as u32).to_le_bytes())?;
            for v in [adv, x, y, w, h] {
                out.write_all(&v.to_le_bytes())?
            }
            out.write_all(&(runs.len() as u32).to_le_bytes())?;
            out.write_all(&runs)?;
            runs.clear();
        }
        Ok(())
    }
}

fn alpha_runs(mut row: &[u8], out: &mut Vec<u8>) {
    let tag = |v| match v {
        0 => 0,
        255 => 64,
        _ => 128,
    };
    while let Some(&first) = row.first() {
        let t = tag(first);
        let n = row
            .iter()
            .take(if t == 128 { 128 } else { 64 })
            .take_while(|&&v| tag(v) == t)
            .count();
        out.push(t + (n - 1) as u8);
        if t == 128 {
            out.extend_from_slice(&row[..n])
        }
        row = &row[n..];
    }
}

fn charset(widgets: &[Value], name: &str) -> Result<BTreeSet<char>> {
    let mut chars = BTreeSet::new();
    for w in widgets
        .iter()
        .filter(|w| w["kind"] == "text" && w["font"] == name)
    {
        let fmt = string(&w["format"])?;
        let literal = fmt.replace("%%", "%");
        let label = !fmt.replace("%%", "").contains('%');
        chars.extend(
            w["missing"]
                .as_str()
                .unwrap_or(if label { &literal } else { "--" })
                .chars(),
        );
        if w["metric"] == "clock" || w["metric"] == "date" {
            let tz = FixedOffset::west_opt(5 * 3600).unwrap();
            let start = tz.with_ymd_and_hms(2026, 1, 1, 0, 0, 0).unwrap();
            let fmt = fmt.replace("%Z", "-05");
            let items: Vec<_> = chrono::format::StrftimeItems::new(&fmt).collect();
            ensure!(
                !items.contains(&chrono::format::Item::Error),
                "invalid clock format {fmt}"
            );
            for i in 0..100 {
                for t in [
                    start + chrono::Duration::seconds(i * 86400 + i % 24 * 3600 + i % 60 * 61),
                    tz.with_ymd_and_hms(2026 + i as i32, 1 + (i % 12) as u32, 15, 0, 0, 0)
                        .unwrap(),
                ] {
                    chars.extend(t.format_with_items(items.iter()).to_string().chars());
                }
            }
        } else {
            let mut it = fmt.chars().peekable();
            let mut seen = false;
            while let Some(ch) = it.next() {
                if ch != '%' || it.next_if_eq(&'%').is_some() {
                    chars.insert(ch);
                    continue;
                }
                while let Some(flag) = it.next_if(|c| "-+ #0".contains(*c)) {
                    if flag == '+' {
                        chars.insert('+');
                    }
                }
                while it.next_if(char::is_ascii_digit).is_some() {}
                if it.next_if_eq(&'.').is_some() {
                    while it.next_if(char::is_ascii_digit).is_some() {}
                }
                ensure!(
                    !seen && matches!(it.next(), Some('d' | 'f')),
                    "format {fmt:?} needs exactly one %d or %f"
                );
                seen = true;
                chars.extend("0123456789-. ".chars());
            }
        }
    }
    Ok(chars)
}

// Compute the first percentage covering each pixel once. Share this exact
// footprint with the static track, including for counterclockwise sweeps.
fn ring_rows(
    (r, width, start, sweep): Ring,
    mut emit: impl FnMut(i32, &[u8]) -> Result<()>,
) -> Result<()> {
    ensure!(
        (1..=2400).contains(&r) && width > 0 && sweep != 0.,
        "invalid ring geometry"
    );
    let mut row = vec![255; (2 * r + 1) as usize];
    let outer = (r as f64 + 0.5).powi(2);
    let inner = (r as f64 + 0.5 - width as f64).max(0.).powi(2);
    for y in -r..=r {
        for (x, p) in (-r..=r).zip(&mut row) {
            *p = 255;
            if (inner..outer).contains(&((x * x + y * y) as f64)) {
                let angle = (y as f64).atan2(x as f64).to_degrees();
                let delta = ((angle - start) * sweep.signum()).rem_euclid(360.);
                if delta <= sweep.abs() {
                    *p = (100. * delta / sweep.abs()).ceil().clamp(1., 100.) as u8;
                }
            }
        }
        emit(y, &row)?;
    }
    Ok(())
}

fn write_rings(dest: &Path, rings: &[Ring]) -> Result<()> {
    let mut out = BufWriter::new(File::create(dest.join("rings.bin"))?);
    out.write_all(b"ARCR")?;
    out.write_all(&[u8::try_from(rings.len())?])?;
    for &ring in rings {
        out.write_all(&(ring.0 as u16).to_le_bytes())?;
        ring_rows(ring, |_, row| {
            let spans = || row.chunk_by(|a, b| (*a == 255) == (*b == 255));
            out.write_all(&[u8::try_from(spans().filter(|s| s[0] != 255).count())?])?;
            let mut x = 0u16;
            for span in spans() {
                if span[0] != 255 {
                    out.write_all(&x.to_le_bytes())?;
                    out.write_all(&(span.len() as u16).to_le_bytes())?;
                    out.write_all(span)?;
                }
                x += span.len() as u16;
            }
            Ok(())
        })?;
    }
    Ok(out.flush()?)
}

fn rect(img: &mut RgbImage, [x, y]: XY, [w, h]: XY, r: i32, c: Color) {
    let r = r.clamp(0, w.min(h).max(0) / 2);
    for j in y.max(0)..(y + h).min(img.height() as i32) {
        let dy = (r - (j - y).min(y + h - 1 - j) - 1).max(0);
        let inset = r - ((r * r - dy * dy) as f64).sqrt().round() as i32;
        for i in (x + inset).max(0)..(x + w - inset).min(img.width() as i32) {
            img.put_pixel(i as u32, j as u32, c);
        }
    }
}
fn line(img: &mut RgbImage, [x, y]: XY, [u, v]: XY, width: i32, c: Color) {
    let n = (u - x).abs().max((v - y).abs()).max(1);
    let horizontal = (u - x).abs() >= (v - y).abs();
    for i in 0..=n {
        let t = i as f64 / n as f64;
        let a = x + ((u - x) as f64 * t).round() as i32;
        let b = y + ((v - y) as f64 * t).round() as i32;
        let d = (width - 1) / 2;
        if horizontal {
            rect(img, [a, b - d], [1, width], 0, c)
        } else {
            rect(img, [a - d, b], [width, 1], 0, c)
        }
    }
}

fn elements(v: &Value) -> &[Value] {
    v.as_array().map_or(&[], Vec::as_slice)
}
fn paint(
    img: &mut RgbImage,
    panel: &Value,
    i: usize,
    base: &Path,
    faces: &HashMap<&str, Face>,
) -> Result<()> {
    let number = |v: &Value, default: i64| v.as_i64().unwrap_or(default) as i32;
    for s in elements(&panel["static"])
        .iter()
        .filter(|s| s["region"] == i)
    {
        match string(&s["kind"])? {
            "image" => {
                let path = crate::asset(&base.join(string(&s["file"])?))?;
                let [x, y] = xy(&s["at"])?;
                imageops::replace(img, &image::open(path)?.into_rgb8(), x.into(), y.into());
            }
            "text" => faces
                .get(string(&s["font"])?)
                .context("unknown static font")?
                .draw(img, s, color(&s["color"])?)?,
            "line" => line(
                img,
                xy(&s["from"])?,
                xy(&s["to"])?,
                number(&s["width"], 1),
                color(&s["color"])?,
            ),
            "rect" => rect(
                img,
                xy(&s["at"])?,
                xy(&s["size"])?,
                number(&s["radius"], 0),
                color(&s["color"])?,
            ),
            k => bail!("unknown static kind {k}"),
        }
    }
    let widgets = elements(&panel["widgets"])
        .iter()
        .filter(|w| w["region"] == i);
    for w in widgets.clone().filter(|w| !w["track"].is_null()) {
        let c = color(&w["track"])?;
        if w["kind"] == "bar" {
            rect(img, xy(&w["at"])?, xy(&w["size"])?, 0, c)
        }
        if w["kind"] == "ring" {
            let [x, y] = xy(&w["center"])?;
            let r = number(&w["radius"], 0);
            ring_rows(
                (
                    r,
                    number(&w["width"], 0),
                    w["start"].as_f64().unwrap_or(135.),
                    w["sweep"].as_f64().unwrap_or(270.),
                ),
                |dy, row| {
                    for (dx, &p) in (-r..=r).zip(row) {
                        if p != 255
                            && let Some(pixel) =
                                img.get_pixel_mut_checked((x + dx) as u32, (y + dy) as u32)
                        {
                            *pixel = c;
                        }
                    }
                    Ok(())
                },
            )?;
        }
    }
    for w in widgets.filter(|w| w["kind"] == "graph" && !w["grid"].is_null()) {
        let g = &w["grid"];
        let [x, y] = xy(&w["at"])?;
        let [width, height] = xy(&w["size"])?;
        let n = number(&g["count"], 0);
        ensure!((2..=height).contains(&n), "invalid grid count");
        for k in 0..n {
            let yy = y + (((height - 1) * k) as f64 / (n - 1) as f64).round_ties_even() as i32;
            line(
                img,
                [x, yy],
                [x + width - 1, yy],
                number(&g["width"], 1),
                color(&g["color"])?,
            );
        }
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
pub fn render(
    panel: &Value,
    base: &Path,
    dest: &Path,
    fonts: &[String],
    rings: &[Ring],
    height: u32,
    rotation: u32,
) -> Result<()> {
    let dir = base.join(panel["font_dir"].as_str().unwrap_or("."));
    let mut data = HashMap::new();
    let specs = panel["fonts"].as_object().into_iter().flatten();
    for (_, spec) in specs.clone() {
        let file = string(&spec["file"])?;
        if !data.contains_key(file) {
            data.insert(
                file,
                fs::read(crate::asset(&dir.join(file))?)
                    .with_context(|| format!("font {file} not found"))?,
            );
        }
    }
    let mut faces = HashMap::new();
    for (name, spec) in specs {
        let mut font = FontRef::try_from_slice(&data[string(&spec["file"])?])?;
        if let Some(weight) = spec.get("weight") {
            ensure!(
                font.set_variation(b"wght", weight.as_f64().context("invalid weight")? as f32),
                "font {name} has no weight axis"
            );
        }
        let size = spec["size"].as_f64().context("missing font size")? as f32;
        ensure!(size > 0. && size <= 2400., "invalid font size");
        let scale =
            size * font.height_unscaled() / font.units_per_em().context("missing font units")?;
        let angle = spec
            .get("angle")
            .map_or(Some(0.), Value::as_f64)
            .unwrap_or(f64::NAN);
        ensure!(
            (-180.0..=180.0).contains(&angle),
            "font {name}: angle is a number of degrees, -180..180"
        );
        faces.insert(
            name.as_str(),
            Face {
                font,
                scale,
                angle,
                tabular: spec["tabular"] == true,
            },
        );
    }
    let mut out = BufWriter::new(File::create(dest.join("glyphs.bin"))?);
    out.write_all(b"WGLY")?;
    out.write_all(&[u8::try_from(fonts.len())?])?;
    for (id, name) in fonts.iter().enumerate() {
        faces.get(name.as_str()).context("unknown font")?.encode(
            &mut out,
            id as u8,
            charset(elements(&panel["widgets"]), name)?,
        )?;
    }
    out.flush()?;
    write_rings(dest, rings)?;
    for (i, region) in elements(&panel["regions"]).iter().enumerate() {
        if region["kind"] != "stats" {
            continue;
        }
        let width = region["width"].as_u64().context("missing width")? as u32;
        let a = color(&region["gradient"][0])?;
        let b = color(&region["gradient"][1])?;
        let mut img = RgbImage::new(width, height);
        for (y, row) in img.rows_mut().enumerate() {
            let t = y as f64 / height.saturating_sub(1).max(1) as f64;
            let c = Rgb(std::array::from_fn(|k| {
                (a[k] as f64 + (b[k] as f64 - a[k] as f64) * t) as u8
            }));
            for p in row {
                *p = c
            }
        }
        paint(&mut img, panel, i, base, &faces)?;
        // Stream transposed rows instead of allocating a second full frame.
        let mut file = BufWriter::new(File::create(dest.join(format!("bg{i}.rgb")))?);
        let mut row = Vec::with_capacity(height as usize * 3);
        for x in 0..width {
            row.clear();
            for y in 0..height {
                let (u, v) = if rotation == 270 {
                    (width - 1 - x, y)
                } else {
                    (x, height - 1 - y)
                };
                row.extend_from_slice(&img.get_pixel(u, v).0);
            }
            file.write_all(&row)?;
        }
        file.flush()?;
    }
    Ok(())
}

#[test]
fn numeric_glyphs_cover_signs_suffixes_and_missing_values() -> Result<()> {
    let mut row = serde_json::json!({"kind":"text","font":"f","metric":"cpu","missing":"N/A"});
    for fmt in ["%+05.1f%%", "%+d%%", "%+9.2f%%"] {
        row["format"] = Value::from(fmt);
        let glyphs = charset(std::slice::from_ref(&row), "f")?;
        assert!("0123456789-.+%N/A ".chars().all(|c| glyphs.contains(&c)));
    }
    for fmt in ["%s", "%d %f", "%", "%*d"] {
        row["format"] = Value::from(fmt);
        assert!(charset(std::slice::from_ref(&row), "f").is_err());
    }
    Ok(())
}
