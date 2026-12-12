//! Bake ARCL tables one frame at a time, in zone-major order.
use anyhow::{Context, Result, bail, ensure};
use serde_json::{Value, json};
use std::{
    f64::consts::{PI, TAU},
    fs::{self, File},
    io::{BufWriter, Write},
    path::Path,
};

fn num(v: &Value, key: &str, default: Option<f64>) -> Result<f64> {
    match v.get(key) {
        Some(x) => x.as_f64(),
        None => default,
    }
    .with_context(|| format!("{key} must be a number"))
}

// MT19937 with the integer seed expansion and 53-bit draws used by random.Random.
// Existing glint animations depend on the exact sequence, including negative seeds.
#[derive(Clone)]
struct Random([u32; 624], usize);
impl Random {
    fn new(seed: u64) -> Self {
        let mut a = [19650218u32; 624];
        let mix = |x: u32, m: u32| (x ^ (x >> 30)).wrapping_mul(m);
        for i in 1..624 {
            a[i] = mix(a[i - 1], 1812433253).wrapping_add(i as u32);
        }
        let mut i = 1;
        for k in 0..1247 {
            let j = if seed > u32::MAX as u64 { k % 2 } else { 0 };
            a[i] = if k < 624 {
                (a[i] ^ mix(a[i - 1], 1664525))
                    .wrapping_add((seed >> (32 * j)) as u32)
                    .wrapping_add(j)
            } else {
                (a[i] ^ mix(a[i - 1], 1566083941)).wrapping_sub(i as u32)
            };
            i += 1;
            if i == 624 {
                a[0] = a[623];
                i = 1;
            }
        }
        a[0] = 1 << 31;
        Self(a, 624)
    }
    fn word(&mut self) -> u32 {
        if self.1 == 624 {
            let a = &mut self.0;
            for i in 0..624 {
                let x = (a[i] & 0x80000000) | (a[(i + 1) % 624] & 0x7fffffff);
                a[i] = a[(i + 397) % 624] ^ (x >> 1) ^ if x & 1 == 1 { 0x9908b0df } else { 0 };
            }
            self.1 = 0;
        }
        let mut x = self.0[self.1];
        self.1 += 1;
        x ^= x >> 11;
        x ^= (x << 7) & 0x9d2c5680;
        x ^= (x << 15) & 0xefc60000;
        x ^ (x >> 18)
    }
    fn draw(&mut self) -> f64 {
        ((u64::from(self.word() >> 5) << 26) | u64::from(self.word() >> 6)) as f64
            / 9007199254740992.
    }
}

type Rgb = [f64; 3];
struct Palette(Vec<(f64, Rgb)>);
impl Palette {
    fn parse(v: &Value, cyclic: bool) -> Result<Self> {
        let a = v
            .as_array()
            .filter(|a| !a.is_empty())
            .context("palette needs at least one colour")?;
        let mut stops = Vec::with_capacity(a.len() + 1);
        let mut prev = 0.;
        for (i, s) in a.iter().enumerate() {
            let (p, c) = if a[0].is_string() {
                (i as f64 / (a.len() - usize::from(!cyclic)).max(1) as f64, s)
            } else {
                ensure!(
                    s.as_array().is_some_and(|s| s.len() == 2),
                    "expected [position, colour]"
                );
                (s[0].as_f64().context("expected numeric position")?, &s[1])
            };
            ensure!(
                (prev..=1.).contains(&p),
                "palette positions must rise from 0..1"
            );
            ensure!(
                !cyclic || i != 0 || p == 0.,
                "a scrolling palette starts at position 0"
            );
            let hex = c
                .as_str()
                .context("expected colour")?
                .trim_start_matches('#');
            ensure!(
                hex.len() == 6 && hex.bytes().all(|b| b.is_ascii_hexdigit()),
                "expected #rrggbb colour"
            );
            let [_, r, g, b] = u32::from_str_radix(hex, 16)?.to_be_bytes();
            stops.push((p, [r, g, b].map(f64::from)));
            prev = p;
        }
        if cyclic && prev < 1. {
            stops.push((1., stops[0].1));
        }
        Ok(Self(stops))
    }
    fn at(&self, v: f64) -> Rgb {
        let s = &self.0;
        if v <= s[0].0 {
            return s[0].1;
        }
        let i = s.partition_point(|&(p, _)| p <= v);
        let (p, a) = s[i - 1];
        let Some(&(q, b)) = s.get(i) else { return a };
        let f = (v - p) * (1. / (q - p));
        std::array::from_fn(|j| a[j] + (b[j] - a[j]) * f)
    }
}

fn aurora(p: &Value) -> Value {
    let wave = |v: &Value| json!({"cycles":v["cycles_per_led_span"],"period":v["period"],"phase_per_zone":v["phase_per_zone"]});
    json!([
        {"kind":"wave","range":"positive","components":[wave(&p["wave1"]),wave(&p["wave2"])],
         "palette":[[0,p["night"]],[1./1.4,p["steel"]],[0.75,p["steel"]],[1,p["ice"]]]},
        {"kind":"breath","period":p["breath"]["period"],"depth":p["breath"]["depth"]},
        {"kind":"glints","mean_interval":p["glints"]["mean_interval"],"duration":p["glints"]["duration"],"palette":[p["glint"]]}
    ])
}

#[derive(Clone, Copy)]
struct Loop {
    leds: usize,
    zones: usize,
    seconds: f64,
    dt: f64,
    frames: u32,
}

type Field = Box<dyn FnMut(f64, &mut [f64])>;
struct Layer {
    field: Field,
    palette: Palette,
    blend: String,
    amount: Option<f64>,
}
const WAVE: [&str; 3] = ["cycles", "period", "phase_per_zone"];

fn layer(s: &Value, l: &Value, timing: Loop, periods: &mut Vec<f64>) -> Result<Layer> {
    let Loop {
        leds,
        zones,
        seconds,
        dt,
        frames,
    } = timing;
    let kind = s["kind"]
        .as_str()
        .context("a layer is a table with a kind")?;
    let keys: &[&str] = match kind {
        "solid" => &[],
        "gradient" => &["axis", "period"],
        "wave" => &["components", "cycles", "period", "phase_per_zone", "range"],
        "breath" => &["period", "depth"],
        "glints" => &["mean_interval", "duration", "seed"],
        _ => bail!("unknown kind {kind}"),
    };
    for k in s.as_object().unwrap().keys() {
        ensure!(
            keys.contains(&k.as_str())
                || ["kind", "palette", "amount", "blend"].contains(&k.as_str()),
            "unknown key {k} for a {kind} layer"
        );
    }
    let mut snap = |p: f64| {
        let period = (seconds / (seconds / p.abs()).round_ties_even().max(1.)).copysign(p);
        periods.push(period);
        period
    };
    let mut cyclic = false;
    let field: Field = match kind {
        "solid" => Box::new(|_, out| out.fill(1.)),
        "gradient" => {
            let period = num(s, "period", Some(0.))?;
            cyclic = period != 0.;
            let p = if cyclic { snap(period) } else { 0. };
            let (stride, n) = match s.get("axis").map_or(Some("leds"), Value::as_str) {
                Some("leds") => (1, leds),
                Some("zones") => (leds, zones),
                Some("both") => (1, leds * zones),
                _ => bail!("axis is leds, zones or both"),
            };
            let span = (n - usize::from(!cyclic)).max(1) as f64;
            Box::new(move |t, out| {
                for (i, v) in out.iter_mut().enumerate() {
                    let x = (i / stride % n) as f64 / span;
                    *v = if cyclic {
                        (x + t / p).rem_euclid(1.)
                    } else {
                        x
                    };
                }
            })
        }
        "wave" => {
            let components = if let Some(cs) = s.get("components") {
                ensure!(
                    WAVE.iter().all(|k| s.get(k).is_none()),
                    "give either components or cycles/period/phase_per_zone"
                );
                cs.as_array()
                    .filter(|a| !a.is_empty())
                    .context("expected nonempty components")?
                    .as_slice()
            } else {
                std::slice::from_ref(s)
            };
            let mut waves = Vec::new();
            for c in components {
                ensure!(
                    s.get("components").is_none()
                        || c.as_object()
                            .is_some_and(|m| m.keys().all(|k| WAVE.contains(&k.as_str()))),
                    "invalid wave component"
                );
                waves.push((
                    num(c, "cycles", Some(1.))?,
                    snap(num(c, "period", None)?),
                    num(c, "phase_per_zone", Some(0.))?,
                ));
            }
            let positive = s["range"] == "positive";
            ensure!(
                positive || s.get("range").is_none() || s["range"] == "full",
                "range is full or positive"
            );
            Box::new(move |t, out| {
                for (i, v) in out.iter_mut().enumerate() {
                    let u = (i % leds) as f64 / leds as f64;
                    let z = (i / leds) as f64;
                    let mut sum = 0.;
                    for &(k, p, ph) in &waves {
                        sum += (TAU * (u * k + if p == 0. { 0. } else { t / p }) + z * ph).sin();
                    }
                    let x = sum / waves.len() as f64;
                    *v = if positive { x.max(0.) } else { (x + 1.) / 2. };
                }
            })
        }
        "breath" => {
            let p = snap(num(s, "period", None)?);
            let d = num(s, "depth", Some(0.25))?;
            ensure!(
                p != 0. && (0.0..=0.5).contains(&d),
                "breath needs a period other than 0 and 0 <= depth <= 0.5"
            );
            Box::new(move |t, out| out.fill((1. - d) + d * (TAU * t / p).sin()))
        }
        "glints" => {
            let mi = num(s, "mean_interval", None)?;
            let dur = num(s, "duration", None)?;
            ensure!(
                mi > 0. && dur > 0. && dur < seconds,
                "glints need mean_interval > 0 and 0 < duration < loop_seconds"
            );
            let seed = s
                .get("seed")
                .or_else(|| l.get("seed"))
                .unwrap_or(&Value::Null);
            let seed = if s.get("seed").is_none() && l.get("seed").is_none() {
                1
            } else {
                seed.as_i64()
                    .context("seed must be an integer")?
                    .unsigned_abs()
            };
            let mut rng = Random::new(seed);
            let mut last = vec![None; leds * zones];
            // Warm up one loop so a glint can straddle the seam. Replay the same draws.
            let mut advance = move |rng: &mut Random, t: f64, out: Option<&mut [f64]>| {
                for strip in last.chunks_mut(leds) {
                    if rng.draw() < dt / mi {
                        strip[(rng.draw() * leds as f64) as usize] = Some(t);
                    }
                }
                if let Some(out) = out {
                    for (x, birth) in out.iter_mut().zip(&last) {
                        let age = birth.map_or(seconds, |b| (t - b).rem_euclid(seconds));
                        *x = if age < dur {
                            (PI * age / dur).sin().powi(2)
                        } else {
                            0.
                        };
                    }
                }
            };
            let mut warm = rng.clone();
            for f in 0..frames {
                advance(&mut warm, f as f64 * dt, None);
            }
            Box::new(move |t, out| {
                if t == seconds {
                    rng = Random::new(seed);
                }
                advance(&mut rng, t, Some(out))
            })
        }
        _ => unreachable!(),
    };
    let white = json!(["#ffffff"]);
    let palette = Palette::parse(
        if kind == "breath" && s.get("palette").is_none() {
            &white
        } else {
            &s["palette"]
        },
        cyclic,
    )?;
    ensure!(
        kind != "solid" || palette.0.len() == 1,
        "a solid layer has one colour"
    );
    let blend = s
        .get("blend")
        .map_or(
            Some(if kind == "breath" { "multiply" } else { "over" }),
            Value::as_str,
        )
        .context("expected blend")?;
    ensure!(
        matches!(blend, "over" | "add" | "multiply" | "max"),
        "blend is one of over, add, multiply, max"
    );
    let amount = if s["amount"] == "field"
        || (s.get("amount").is_none() && matches!(kind, "glints" | "breath"))
    {
        None
    } else {
        let a = num(s, "amount", Some(1.))?;
        ensure!((0.0..=1.).contains(&a), "amount must be in 0..1");
        Some(a)
    };
    Ok(Layer {
        field,
        palette,
        blend: blend.into(),
        amount,
    })
}

pub fn build(theme: &Value, dest: &Path) -> Result<Value> {
    let l = &theme["lights"];
    let count = |key: &str, default: u64, max: u64| {
        l.get(key)
            .map_or(Some(default), Value::as_u64)
            .filter(|n| (1..=max).contains(n))
            .map(|n| n as usize)
            .with_context(|| format!("lights: {key} must be an integer in 1..{max}"))
    };
    let zones = count("zones", 4, 8)?;
    let leds = count("leds", 40, 120)?;
    let path = dest.join("lights.bin");
    let header = |version: u8, rate: u16, off: u8, frames: u32| {
        let mut bytes = *b"ARCL\0\0\0\0\0\0\0\0\0\0\0\0";
        bytes[4] = version;
        bytes[6..8].copy_from_slice(&rate.to_le_bytes());
        bytes[8] = zones as u8;
        bytes[9] = off;
        bytes[10] = leds as u8;
        bytes[12..].copy_from_slice(&frames.to_le_bytes());
        bytes
    };
    fs::create_dir_all(dest)?;
    if l["kind"] == "off" {
        fs::write(path, header(1, 0, 1, 0))?;
        return Ok(json!({"kind":"off","zones":zones,"leds":leds}));
    }
    ensure!(l["kind"] == "baked", "lights kind must be off or baked");
    let fps = num(l, "fps", None)?;
    let rate = fps * 100.;
    ensure!(
        (1.0..=100.).contains(&fps) && (rate - rate.round()).abs() <= 1e-6,
        "lights: fps must be a number in 1..100 in steps of 0.01"
    );
    let seconds = num(l, "loop_seconds", None)?;
    ensure!(seconds > 0., "lights: loop_seconds must be > 0");
    let frames = fps * seconds;
    ensure!(
        (frames - frames.round()).abs() <= 1e-6
            && (1.0..=u32::MAX as f64).contains(&frames.round()),
        "lights: fps x loop_seconds must be a whole number of frames in 1..4294967295"
    );
    let frames = frames.round() as u32;
    let dt = 1. / fps;
    let timing = Loop {
        leds,
        zones,
        seconds,
        dt,
        frames,
    };
    let level = num(l, "level", Some(1.))?;
    let effect = l
        .get("effect")
        .map_or(Some("layers"), Value::as_str)
        .context("expected lights effect")?;
    let preset;
    let specs = match effect {
        "layers" => &l["layers"],
        "aurora" => {
            preset = aurora(&l["params"]);
            &preset
        }
        "effect.py" => bail!(
            "lights: effect.py cannot run in the native builder. Use [[lights.layers]] or the aurora preset"
        ),
        _ => bail!("lights: expected layers or aurora, got {effect}"),
    };
    let mut periods = Vec::new();
    let mut layers = Vec::new();
    for (i, s) in specs
        .as_array()
        .filter(|a| !a.is_empty())
        .context("lights needs at least one [[lights.layers]]")?
        .iter()
        .enumerate()
    {
        if s["kind"] != "off" {
            layers.push(
                layer(s, l, timing, &mut periods)
                    .with_context(|| format!("lights layer {i} ({effect})"))?,
            );
        }
    }
    let mut file = BufWriter::new(File::create(path)?);
    let (version, rate) = if fps.fract() == 0. {
        (1, fps as u16)
    } else {
        (2, rate.round() as u16)
    };
    file.write_all(&header(version, rate, 0, frames))?;
    let n = zones * leds;
    let mut acc = vec![[0.; 3]; n];
    let mut field = vec![0.; n];
    let mut first = vec![0; 3 * n];
    let mut prev = first.clone();
    let mut curr = first.clone();
    let mut step = 0;
    let diff = |a: &[u8], b: &[u8]| a.iter().zip(b).map(|(x, y)| x.abs_diff(*y)).max().unwrap();
    for f in 0..=frames {
        let t = if f == frames { seconds } else { f as f64 * dt };
        acc.fill([0.; 3]);
        for layer in &mut layers {
            (layer.field)(t, &mut field);
            for (rgb, &v) in acc.iter_mut().zip(&field) {
                ensure!(v.is_finite(), "lights: non-finite field value");
                let a = layer.amount.unwrap_or(v);
                for (x, c) in rgb.iter_mut().zip(layer.palette.at(v)) {
                    *x = match layer.blend.as_str() {
                        "over" => *x + (c - *x) * a,
                        "add" => *x + c * a,
                        "multiply" => *x * (c / 255.) * a,
                        _ => x.max(c * a),
                    };
                }
            }
        }
        for (x, c) in curr.iter_mut().zip(acc.iter().flatten()) {
            *x = (c * level + 0.5) as u8;
        }
        if f == frames {
            break;
        }
        if f == 0 {
            first.copy_from_slice(&curr);
        } else if (f - 1) % (frames / 200).max(1) == 0 {
            step = step.max(diff(&curr, &prev));
        }
        file.write_all(&curr)?;
        std::mem::swap(&mut prev, &mut curr);
    }
    let seam = diff(&curr, &first);
    ensure!(seam <= 1, "lights loop is not seamless (seam diff {seam})");
    file.flush()?;
    Ok(
        json!({"kind":"baked","effect":effect,"fps":l["fps"],"zones":zones,"leds":leds,
        "bytes":16+frames as u64*3*n as u64,"periods_s":periods,"frames":frames,"seam_max_diff":seam,"typical_step_max":step}),
    )
}

#[test]
fn off_header_and_hardware_bounds() -> Result<()> {
    let dir = tempfile::tempdir()?;
    for zones in [0, 1, 8, 9] {
        for leds in [0, 1, 120, 121] {
            let t = json!({"lights":{"kind":"off","zones":zones,"leds":leds}});
            let result = build(&t, dir.path());
            if !(1..=8).contains(&zones) || !(1..=120).contains(&leds) {
                assert!(result.is_err());
                continue;
            }
            result?;
            let header = fs::read(dir.path().join("lights.bin"))?;
            assert_eq!(header.len(), 16);
            assert_eq!(&header[..4], b"ARCL");
            assert_eq!(&header[8..], &[zones, 1, leds, 0, 0, 0, 0, 0]);
        }
    }
    Ok(())
}
