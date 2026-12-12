//! Encode the player's little-endian ARCP v6 records.
use anyhow::{Context, Result, bail, ensure};
use serde_json::{Value, json};
use std::{
    fs,
    io::Write,
    path::{Path, PathBuf},
};

type Ring = (i32, i32, f64, f64);
type Pair = [i32; 2];
const METRICS: [&str; 9] = [
    "cpu", "temp", "ram", "disk", "net_down", "net_up", "uptime_h", "clock", "date",
];
const MAXIMA: [f64; 7] = [100., 150., 100., 100., 100000., 100000., 1000000.];

fn keys(v: &Value, allowed: &str) -> Result<()> {
    for k in v.as_object().context("expected a table")?.keys() {
        ensure!(
            allowed.split_whitespace().any(|s| s == k),
            "unknown keys [{k}]"
        );
    }
    Ok(())
}
fn string<'a>(v: &'a Value, k: &str) -> Result<&'a str> {
    v[k].as_str()
        .with_context(|| format!("{k} must be a string"))
}
fn integer(v: &Value, k: &str, default: i32) -> Result<i32> {
    v.get(k).map_or(Ok(default), |n| {
        n.as_i64()
            .and_then(|n| n.try_into().ok())
            .with_context(|| format!("{k} must be an integer"))
    })
}
fn number(v: &Value, k: &str, default: f64) -> Result<f64> {
    v.get(k)
        .map_or(Some(default), Value::as_f64)
        .filter(|n| n.is_finite())
        .with_context(|| format!("{k} must be a finite number"))
}
fn pair(v: &Value, k: &str) -> Result<Pair> {
    serde_json::from_value(v[k].clone()).with_context(|| format!("{k} must be two integers"))
}
fn range(v: &Value, k: &str) -> Result<[f64; 2]> {
    let [lo, hi]: [f64; 2] =
        serde_json::from_value(v[k].clone()).with_context(|| format!("{k} must be [lo, hi]"))?;
    ensure!(lo < hi, "{k} must be [lo, hi] with lo < hi");
    Ok([lo, hi])
}
fn colour(v: &Value) -> Result<[u8; 3]> {
    Ok(crate::graphics::color(v)?.0)
}
fn fixed(out: &mut Vec<u8>, s: &str, size: usize) -> Result<()> {
    ensure!(s.len() < size, "{s:?} is longer than {} bytes", size - 1);
    out.extend(s.as_bytes());
    out.resize(out.len() + size - s.len(), 0);
    Ok(())
}
fn words(out: &mut Vec<u8>, values: &[i32]) -> Result<()> {
    for &n in values {
        out.extend(u16::try_from(n)?.to_le_bytes());
    }
    Ok(())
}
fn device(panel: &Value, out: &mut Vec<u8>) -> Result<Value> {
    let mut d = json!({"port":"hongtai-cdc","usb":"33c3:7792","reports":[2400,1080],"framebuffer":[1080,2400],"rotation":90,"pixels":"jpeg"});
    if let Some(over) = panel.get("device") {
        for (k, v) in over.as_object().context("expected table")? {
            ensure!(d.get(k).is_some(), "unknown keys [{k}]");
            d[k] = v.clone();
        }
    }
    ensure!(d["port"] == "hongtai-cdc", "port must be hongtai-cdc");
    let usb = string(&d, "usb")?;
    ensure!(
        usb.len() == 9
            && usb.bytes().enumerate().all(|(i, c)| if i == 4 {
                c == b':'
            } else {
                c.is_ascii_digit() || (b'a'..=b'f').contains(&c)
            }),
        "usb wants vendor:product, four lowercase hex digits each"
    );
    let [rw, rh] = pair(&d, "reports")?;
    let [fw, fh] = pair(&d, "framebuffer")?;
    ensure!(
        (1..65536).contains(&rw) && (1..65536).contains(&rh),
        "reports: two sizes 1..65535"
    );
    ensure!(
        (1..=2400).contains(&fw) && (1..=2400).contains(&fh),
        "framebuffer: width and height 1..2400"
    );
    let rot = integer(&d, "rotation", 90)?;
    ensure!(matches!(rot, 90 | 270), "rotation: 90 or 270");
    let px = ["jpeg", "rgb565be", "rgb565le"]
        .iter()
        .position(|&p| d["pixels"] == p)
        .context("pixels: jpeg, rgb565be or rgb565le")?;
    ensure!(
        px == 0 || fw * fh * 2 <= 260 * 1024,
        "framebuffer over 266240 bytes per frame"
    );
    out.extend([0, px as u8]);
    words(
        out,
        &[
            rot,
            i32::from_str_radix(&usb[..4], 16)?,
            i32::from_str_radix(&usb[5..], 16)?,
            rw,
            rh,
            fw,
            fh,
        ],
    )?;
    Ok(d)
}

#[derive(Default)]
struct Records {
    count: u8,
    data: Vec<u8>,
}
impl Records {
    fn push(&mut self, limit: u8, what: &str) -> Result<u8> {
        ensure!(self.count < limit, "at most {limit} {what}");
        self.count += 1;
        Ok(self.count - 1)
    }
    fn append(self, out: &mut Vec<u8>) {
        out.push(self.count);
        out.extend(self.data);
    }
}

#[derive(Default)]
struct Panel {
    sources: Records,
    graphs: Records,
    marks: Records,
    heads: Records,
    metrics: Vec<(String, f64)>,
    fonts: Vec<String>,
    rings: Vec<Ring>,
    sprites: Vec<(PathBuf, Pair)>,
    sprite_file: Option<fs::File>,
    widgets: Vec<u8>,
}
impl Panel {
    fn source(&mut self, name: &str, s: &Value) -> Result<()> {
        ensure!(
            (1..=16).contains(&name.len())
                && name.as_bytes()[0].is_ascii_lowercase()
                && name
                    .bytes()
                    .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'_'),
            "a name is a lowercase letter then up to 15 of a-z, 0-9, _"
        );
        ensure!(!METRICS.contains(&name), "built-in metric");
        keys(s, "path key field scale offset rate range")?;
        let path = string(s, "path")?;
        ensure!(!path.is_empty(), "path is empty");
        ensure!(
            path.bytes().all(|b| b.is_ascii_graphic()),
            "path has a space, control or non-ASCII character"
        );
        ensure!(
            path.starts_with('/') && path != "/",
            "path is not an absolute file path"
        );
        ensure!(
            !path[1..].split('/').any(|p| matches!(p, "" | "." | "..")),
            "path has an empty, '.' or '..' component"
        );
        let key = s
            .get("key")
            .map_or(Some(""), Value::as_str)
            .filter(|k| k.len() <= 31 && k.bytes().all(|b| (32..127).contains(&b)))
            .context("key must be printable ASCII, at most 31 bytes")?;
        let field =
            u8::try_from(integer(s, "field", 0)?).context("field must be an integer 0..255")?;
        let rate = s
            .get("rate")
            .map_or(Some(false), Value::as_bool)
            .context("rate must be true or false")?;
        let [lo, hi] = range(s, "range")?;
        self.metrics.push((name.into(), hi));
        self.sources.push(8, "metric sources")?;
        let out = &mut self.sources.data;
        fixed(out, path, 128)?;
        fixed(out, key, 32)?;
        out.extend([field, rate as u8, 0, 0]);
        for n in [number(s, "scale", 1.)?, number(s, "offset", 0.)?, lo, hi] {
            out.extend(n.to_le_bytes());
        }
        Ok(())
    }

    fn metric(&self, s: &Value) -> Result<u8> {
        let name = string(s, "metric")?;
        METRICS
            .iter()
            .position(|&m| m == name)
            .or_else(|| {
                self.metrics
                    .iter()
                    .position(|(m, _)| m == name)
                    .map(|i| i + METRICS.len())
            })
            .map(|i| i as u8)
            .with_context(|| format!("unknown metric {name:?}"))
    }

    fn graph(&mut self, w: &Value, wi: u8, region: Pair, r: &mut Widget) -> Result<()> {
        keys(
            w,
            "region kind metric at size window period scale lo floor line fill fill_alpha line_width grid second",
        )?;
        let [x, y] = r.at;
        let [width, height] = r.size;
        ensure!(
            width >= 2
                && height >= 2
                && x >= 0
                && y >= 0
                && x <= region[0] - width
                && y <= region[1] - height,
            "graph must lie inside the region"
        );
        let period = integer(w, "period", 1)?;
        let window = integer(w, "window", 0)?;
        ensure!(
            (1..=3600).contains(&period) && window % period == 0,
            "window must be a whole number of periods (1..3600)"
        );
        let n = window / period;
        ensure!(
            (2..=width).contains(&n),
            "window / period = {n} samples; a graph shows 2..its width ({width}) samples"
        );
        let lw = number(w, "line_width", 2.)? * 4.;
        ensure!(
            lw.fract() == 0. && (1.0..=64.).contains(&lw) && lw <= f64::from(height * 2),
            "line_width is 0.25..16 px in steps of 0.25, at most half the height"
        );
        let auto = w["scale"] == "auto";
        let [lo, hi] = if auto {
            let lo = number(w, "lo", 0.)?;
            let top = number(w, "floor", f64::NAN)?;
            ensure!(lo < top, "an auto scale needs lo < floor");
            [lo, top]
        } else {
            ensure!(
                w.get("lo").is_none() && w.get("floor").is_none(),
                "lo and floor are for scale = auto"
            );
            range(w, "scale")?
        };
        if let Some(g) = w.get("grid") {
            keys(g, "count color width")?;
            ensure!(
                (2..=height).contains(&integer(g, "count", 0)?),
                "grid count must be 2..height"
            );
            colour(&g["color"])?;
            integer(g, "width", 1)?;
        }
        let mut second = 255;
        let mut colours = [[0; 6]; 2];
        let mut alpha = [0; 2];
        let mut a = 0.18;
        for (i, s) in std::iter::once(w).chain(w.get("second")).enumerate() {
            if i == 1 {
                keys(s, "metric line fill fill_alpha").context("second")?;
            }
            let m = self.metric(s)? as usize;
            ensure!(
                !matches!(m, 7 | 8),
                "series {} metric must be numeric",
                i + 1
            );
            let max = if m < MAXIMA.len() {
                MAXIMA[m]
            } else {
                self.metrics[m - METRICS.len()].1
            };
            ensure!(
                !auto || (max - lo) / (hi - lo) < 524288.,
                "2^19 times the floor above lo or more; raise the floor"
            );
            if i == 1 {
                second = m as u8;
            }
            let line = colour(&s["line"])
                .with_context(|| format!("series {} needs a line colour", i + 1))?;
            colours[i][..3].copy_from_slice(&line);
            colours[i][3..].copy_from_slice(&s.get("fill").map_or(Ok(line), colour)?);
            a = number(s, "fill_alpha", a)?;
            ensure!((0.0..=1.).contains(&a), "fill_alpha is 0..1");
            alpha[i] = (255. * a).round_ties_even() as u8;
        }
        r.colours = colours[0];
        r.reference = self.graphs.push(8, "graphs")?;
        let out = &mut self.graphs.data;
        out.extend([wi, second, lw as u8, auto as u8]);
        out.extend(colours[1]);
        out.extend(alpha);
        words(out, &[n, period])?;
        out.extend(lo.to_le_bytes());
        out.extend(hi.to_le_bytes());
        Ok(())
    }
    fn sprite(&mut self, name: &str, base: &Path, dest: &Path) -> Result<(u8, Pair)> {
        let path = crate::asset(&base.join(name))?.canonicalize()?;
        if let Some(i) = self.sprites.iter().position(|(p, _)| p == &path) {
            return Ok((i as u8, self.sprites[i].1));
        }
        let id = self.sprites.len() as u8;
        ensure!(id < 16, "at most 16 images (marks and heads)");
        let mut reader = image::ImageReader::open(&path)?.with_guessed_format()?;
        let mut limits = image::Limits::default();
        limits.max_image_width = Some(256);
        limits.max_image_height = Some(256);
        reader.limits(limits);
        let im = reader
            .decode()
            .with_context(|| format!("sprite {name} must decode at most 256x256"))?
            .into_rgba8();
        let size = [im.width() as i32, im.height() as i32];
        if id == 0 {
            let mut f = fs::File::create(dest.join("sprites.bin"))?;
            f.write_all(b"ARCI\0")?;
            self.sprite_file = Some(f);
        }
        let f = self.sprite_file.as_mut().context("missing sprite file")?;
        for n in size {
            f.write_all(&(n as u16).to_le_bytes())?;
        }
        f.write_all(&im)?;
        self.sprites.push((path, size));
        Ok((id, size))
    }

    fn marks(&mut self, w: &Value, wi: u8, size: Pair, base: &Path, dest: &Path) -> Result<()> {
        keys(
            w,
            "region kind metric at size style mark last head pitch track reached stagger id direction",
        )
        .context("a bar with style marks")?;
        ensure!(
            w.get("direction").is_none_or(|d| d == "right"),
            "a bar with style marks runs to the right only"
        );
        let pitch = integer(w, "pitch", 0)?;
        let stagger = integer(w, "stagger", 0)?;
        ensure!(
            (1..=65535).contains(&pitch),
            "pitch must be 1..65535 pixels"
        );
        ensure!((-127..=127).contains(&stagger), "stagger must be -127..127");
        let mut ids = [255; 4];
        for (i, k) in ["mark", "last", "head", "reached"]
            .iter()
            .copied()
            .enumerate()
        {
            if i != 0 && w.get(k).is_none() {
                continue;
            }
            let (id, [sw, sh]) = self.sprite(string(w, k)?, base, dest)?;
            let tall = if k == "head" { sh } else { sh + stagger.abs() };
            ensure!(
                sw <= size[0] && tall <= size[1],
                "{k} ({sw}x{sh}, stagger {stagger}) does not fit the bar"
            );
            ids[i] = id;
        }
        self.marks.push(255, "marks")?;
        let out = &mut self.marks.data;
        out.extend([wi, ids[0], ids[1], ids[2]]);
        words(out, &[pitch])?;
        out.extend([ids[3].wrapping_add(1), stagger as u8]);
        Ok(())
    }
    fn head(
        &mut self,
        wi: u8,
        sprite: (u8, Pair),
        geo: Ring,
        center: Pair,
        region: Pair,
    ) -> Result<()> {
        let (sid, [sw, sh]) = sprite;
        let (radius, width, start, sweep) = geo;
        let rc = radius as f64 - width as f64 / 2.;
        self.heads.push(8, "ring heads")?;
        let out = &mut self.heads.data;
        out.extend([wi, sid, 0, 0]);
        for pct in 0..=100 {
            let angle = (start + sweep * pct as f64 / 100.).to_radians();
            let x = (center[0] as f64 + rc * angle.cos() + 0.5).floor() as i32;
            let y = (center[1] as f64 + rc * angle.sin() + 0.5).floor() as i32;
            ensure!(
                x >= sw / 2
                    && y >= sh / 2
                    && x <= region[0] - sw + sw / 2
                    && y <= region[1] - sh + sh / 2,
                "the ring's head ({sw}x{sh}) leaves the region at {pct}"
            );
            words(out, &[x, y])?;
        }
        Ok(())
    }
    fn widget(&mut self, w: &Value, wi: u8, layout: &Layout) -> Result<()> {
        let ri = w["region"].as_u64().context("region must be an index")? as usize;
        let region = layout.regions.get(ri).context("unknown region")?;
        ensure!(
            region["kind"] == "stats",
            "region {ri} is not a stats region"
        );
        let bounds = [integer(region, "width", 0)?, layout.size[1]];
        let mut r = Widget {
            region: ri as u8,
            metric: self.metric(w)?,
            missing: "--".into(),
            ..Widget::default()
        };
        let kind = string(w, "kind")?;
        r.at = pair(w, if kind == "ring" { "center" } else { "at" })?;
        if matches!(kind, "graph" | "bar") {
            r.size = pair(w, "size")?;
        }
        r.kind = match kind {
            "text" => {
                let name = string(w, "font")?;
                ensure!(
                    layout.panel["fonts"].get(name).is_some(),
                    "unknown font {name:?}"
                );
                r.reference = index(&mut self.fonts, name.to_owned())?;
                r.format = string(w, "format")?;
                let clock = matches!(r.metric, 7 | 8);
                if w.get("missing").is_some() {
                    r.missing = string(w, "missing")?.to_owned();
                } else if !r.format.replace("%%", "").contains('%') {
                    r.missing = r.format.replace("%%", "%");
                }
                let anchor = w
                    .get("anchor")
                    .map_or(Some("la"), Value::as_str)
                    .context("invalid anchor")?
                    .as_bytes();
                ensure!(anchor.len() == 2, "invalid anchor");
                r.ha = b"lmr"
                    .iter()
                    .position(|&c| c == anchor[0])
                    .context("invalid horizontal anchor")? as u8;
                r.va = b"ams"
                    .iter()
                    .position(|&c| c == anchor[1])
                    .context("invalid vertical anchor")? as u8;
                r.colours[..3].copy_from_slice(&colour(&w["color"])?);
                if w.get("travel").is_some() {
                    r.size = pair(w, "travel")?;
                    ensure!(
                        r.size
                            .iter()
                            .zip(layout.size)
                            .all(|(&x, b)| (-b..=b).contains(&x)),
                        "travel exceeds panel size"
                    );
                    ensure!(!clock, "a clock or date text does not travel");
                    ensure!(
                        w.get("follow").is_none(),
                        "a text that follows a ring's head does not travel"
                    );
                }
                if let Some(id) = w.get("follow") {
                    let t = layout
                        .widgets
                        .iter()
                        .position(|other| {
                            other.get("id") == Some(id)
                                && other["kind"] == "ring"
                                && other.get("head").is_some()
                                && other["region"] == w["region"]
                        })
                        .with_context(|| {
                            format!("follow {id} names no ring with a head in its region")
                        })?;
                    r.ramp[1] = t as i32 + 1;
                }
                0
            }
            "bar" if w["style"] == "marks" => {
                self.marks(w, wi, r.size, layout.base, layout.dest)?;
                2
            }
            "ring" | "bar" => {
                ensure!(
                    w["colors"].as_array().is_some_and(|v| v.len() == 2),
                    "expected two colors"
                );
                for i in 0..2 {
                    r.colours[3 * i..3 * i + 3].copy_from_slice(&colour(&w["colors"][i])?);
                }
                r.ramp = if w.get("ramp").is_some() {
                    pair(w, "ramp")?
                } else {
                    [0, 100]
                };
                if kind == "ring" {
                    let radius = integer(w, "radius", 0)?;
                    let width = integer(w, "width", 0)?;
                    ensure!(
                        (1..=2400).contains(&radius) && width > 0,
                        "invalid ring radius or width"
                    );
                    let start = number(w, "start", 135.)?;
                    let sweep = number(w, "sweep", 270.)?;
                    ensure!(
                        start.abs() <= 360. && sweep.abs() <= 360.,
                        "ring start and sweep must be -360..360 degrees"
                    );
                    ensure!(sweep != 0., "ring sweep is not 0");
                    let geo = (radius, width, start, sweep);
                    r.reference = index(&mut self.rings, geo)?;
                    ensure!(r.reference < 8, "at most 8 ring geometries");
                    if w.get("head").is_some() {
                        let spr = self.sprite(string(w, "head")?, layout.base, layout.dest)?;
                        self.head(wi, spr, geo, r.at, bounds)?;
                    }
                    1
                } else {
                    ensure!(
                        w.get("style").is_none_or(|s| s == "fill"),
                        "bar style is fill or marks"
                    );
                    ensure!(
                        w.get("direction").is_none_or(|d| d == "right" || d == "up"),
                        "bar direction is right or up"
                    );
                    r.va = (w["direction"] == "up") as u8;
                    2
                }
            }
            "graph" => {
                r.missing.clear();
                self.graph(w, wi, bounds, &mut r).context("graph")?;
                3
            }
            _ => bail!("unknown kind {kind}"),
        };
        r.encode(&mut self.widgets)
    }
}
fn index<T: PartialEq>(items: &mut Vec<T>, v: T) -> Result<u8> {
    if let Some(i) = items.iter().position(|t| t == &v) {
        return Ok(i as u8);
    }
    let id = items.len().try_into()?;
    items.push(v);
    Ok(id)
}

#[derive(Default)]
struct Widget<'a> {
    kind: u8,
    region: u8,
    metric: u8,
    reference: u8,
    ha: u8,
    va: u8,
    at: Pair,
    size: Pair,
    colours: [u8; 6],
    ramp: Pair,
    format: &'a str,
    missing: String,
}
impl Widget<'_> {
    fn encode(self, out: &mut Vec<u8>) -> Result<()> {
        out.extend([
            self.kind,
            self.region,
            self.metric,
            self.reference,
            self.ha,
            self.va,
        ]);
        for n in self.at.into_iter().chain(self.size) {
            out.extend(i16::try_from(n)?.to_le_bytes());
        }
        out.extend(self.colours);
        for n in self.ramp {
            out.extend(i16::try_from(n)?.to_le_bytes());
        }
        fixed(out, self.format, 32)?;
        fixed(out, &self.missing, 8)
    }
}
struct Layout<'a> {
    panel: &'a Value,
    regions: &'a [Value],
    widgets: &'a [Value],
    size: Pair,
    base: &'a Path,
    dest: &'a Path,
}
pub fn build(panel: &Value, base: &Path, dest: &Path, cache: &Path) -> Result<Value> {
    use std::io::{Seek, SeekFrom};
    let mut out = Vec::from(*b"ARCP");
    let mut dev_record = Vec::new();
    let dev = device(panel, &mut dev_record).context("[panel.device]")?;
    let [height, width] = pair(&dev, "framebuffer")?;
    let rotation = integer(&dev, "rotation", 90)? as u32;
    let size = [width, height];
    ensure!(
        panel.get("size").is_none() || pair(panel, "size")? == size,
        "panel size is not the device's landscape {size:?}"
    );
    let fps = integer(panel, "fps", 12)?;
    let quality = u8::try_from(integer(panel, "quality", 85)?)?;
    let brightness = u8::try_from(integer(panel, "brightness", 70)?)?;
    let regions = panel["regions"].as_array().context("panel needs regions")?;
    let widgets = match panel.get("widgets") {
        Some(v) => v.as_array().context("expected widgets array")?.as_slice(),
        None => &[],
    };
    words(&mut out, &[6, fps])?;
    out.extend([
        brightness,
        quality,
        regions.len().try_into()?,
        widgets.len().try_into()?,
    ]);
    words(&mut out, &size)?;
    out.extend(dev_record);
    let mut x = 0;
    let mut videos = vec![];
    for (i, r) in regions.iter().enumerate() {
        let w = integer(r, "width", 0)?;
        ensure!(
            integer(r, "x", -1)? == x && w > 0 && w <= width - x,
            "region {i}: regions must tile the width left to right"
        );
        let row = if rotation == 270 { width - x - w } else { x };
        ensure!(
            row % 16 == 0 && (w % 16 == 0 || row + w == width),
            "region {i}: regions must start on a 16-row framebuffer boundary"
        );
        let (kind, name) = match string(r, "kind")? {
            "stats" => (1, format!("bg{i}.rgb")),
            "video" => {
                ensure!(
                    dev["pixels"] == "jpeg",
                    "region {i}: a {} screen takes stats regions only (no video)",
                    dev["pixels"]
                );
                let name = format!("strips{i}.bin");
                videos.push((r, dest.join(&name), row as u32));
                (0, name)
            }
            k => bail!("region {i}: unknown kind {k}"),
        };
        out.extend([kind, 0]);
        words(&mut out, &[x, w])?;
        fixed(&mut out, &name, 64)?;
        x += w;
    }
    ensure!(x == width, "regions cover {x}px of {width}");
    let mut p = Panel::default();
    if let Some(s) = panel.get("sources") {
        for (name, src) in s.as_object().context("expected sources table")? {
            p.source(name, src)
                .with_context(|| format!("source {name:?}"))?;
        }
    }
    fs::create_dir_all(dest)?;
    let layout = Layout {
        panel,
        regions,
        widgets,
        size,
        base,
        dest,
    };
    for (i, w) in widgets.iter().enumerate() {
        if let Some(id) = w.get("id") {
            ensure!(
                id.is_string() && !widgets[..i].iter().any(|prev| prev.get("id") == Some(id)),
                "widget {i}: id {id} is not a unique string"
            );
        }
        p.widget(w, i as u8, &layout)
            .with_context(|| format!("widget {i}"))?;
    }
    crate::graphics::render(
        panel,
        base,
        dest,
        &p.fonts,
        &p.rings,
        height as u32,
        rotation,
    )?;
    for (r, target, row) in videos {
        crate::bake(
            r,
            base,
            &target,
            cache,
            fps as u32,
            quality as u32,
            rotation,
            row,
            height as u32,
        )?;
    }
    out.extend(p.widgets);
    p.sources.append(&mut out);
    let graphs = p.graphs.count;
    p.graphs.append(&mut out);
    // Older v6 bundles end at graphs, or at marks if there are no ring heads.
    if let Some(mut f) = p.sprite_file {
        f.seek(SeekFrom::Start(4))?;
        f.write_all(&[p.sprites.len() as u8])?;
        p.marks.append(&mut out);
        if p.heads.count > 0 {
            p.heads.append(&mut out);
        }
    }
    fs::write(dest.join("panel.bin"), out)?;
    let fonts: Value = p
        .fonts
        .into_iter()
        .enumerate()
        .map(|(i, n)| (n, Value::from(i)))
        .collect();
    let sources: Vec<_> = p.metrics.into_iter().map(|(name, _)| name).collect();
    Ok(
        json!({"fps":fps,"brightness":brightness,"quality":quality,"regions":regions.len(),"widgets":widgets.len(),"fonts":fonts,"rings":p.rings,"sources":sources,"graphs":graphs,"device":dev}),
    )
}
