// Build-side only. The runtime package has no dependencies on this executable.
mod graphics;
mod lights;
mod panel;
mod theme;
use anyhow::{Context, Result, bail, ensure};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::{
    collections::BTreeSet,
    env, fs, io,
    path::{Path, PathBuf},
    process::Command,
    sync::Mutex,
};

static INPUTS: Mutex<BTreeSet<PathBuf>> = Mutex::new(BTreeSet::new());
fn asset(path: &Path) -> Result<PathBuf> {
    let p = path
        .canonicalize()
        .with_context(|| format!("reading {}", path.display()))?;
    INPUTS.lock().unwrap().insert(p.clone());
    Ok(p)
}
fn bin(name: &str) -> Result<PathBuf> {
    Ok(env::current_exe()?
        .parent()
        .context("binary directory")?
        .join(name))
}
fn digest(p: &Path) -> Result<String> {
    let mut sha = Sha256::new();
    io::copy(
        &mut fs::File::open(p).with_context(|| p.display().to_string())?,
        &mut sha,
    )?;
    Ok(format!("{:x}", sha.finalize()))
}
fn run(cmd: &mut Command) -> Result<String> {
    let out = cmd
        .output()
        .with_context(|| format!("starting {:?}", cmd.get_program()))?;
    ensure!(
        out.status.success(),
        "{:?} {} {} {}",
        cmd.get_program(),
        out.status,
        String::from_utf8_lossy(&out.stdout),
        String::from_utf8_lossy(&out.stderr)
    );
    Ok(String::from_utf8(out.stdout)?)
}

// Linux executes the CI helpers directly. On macOS the same static binaries
// run inside a disposable Linux container via a tar stream, without host mounts.
fn helper(dir: &Path, name: &str, args: &[String]) -> Result<String> {
    let exe = bin(name)?;
    let mut cmd = if cfg!(target_os = "linux") && cfg!(target_arch = "x86_64") {
        Command::new(exe)
    } else {
        let mut c = Command::new(bin("linux-run")?);
        c.arg(exe);
        c
    };
    run(cmd.current_dir(dir).env("TZ", "America/Bogota").args(args))
}

fn source(spec: &Value, base: &Path, cache: &Path) -> Result<PathBuf> {
    if let Some(s) = spec.as_str() {
        return asset(&base.join(s));
    }
    let url = spec["url"].as_str().context("source URL")?;
    let want = spec["sha256"].as_str().context("source SHA256")?;
    ensure!(
        want.len() == 64 && want.bytes().all(|b| b.is_ascii_hexdigit()),
        "invalid SHA256"
    );
    let path = cache.join(want);
    if !path.is_file() {
        let tmp = tempfile::NamedTempFile::new_in(cache)?;
        run(Command::new("curl")
            .args(["-fsSL", "--retry", "3", "-o"])
            .arg(tmp.path())
            .args(["--", url]))?;
        ensure!(digest(tmp.path())? == want, "download digest mismatch");
        tmp.persist(&path)?;
    }
    Ok(path)
}

#[allow(clippy::too_many_arguments)]
fn bake(
    r: &Value,
    base: &Path,
    target: &Path,
    cache: &Path,
    fps: u32,
    quality: u32,
    rotation: u32,
    row: u32,
    height: u32,
) -> Result<()> {
    let input = source(&r["source"], base, cache)?;
    let hash = digest(&input)?;
    if let Some(want) = r["source"]["sha256"].as_str() {
        ensure!(hash == want, "cached source digest mismatch")
    }
    let key = json!([
        hash,
        r["start"],
        r["duration"],
        r["filter"],
        r["intermediate_q"],
        fps,
        quality,
        rotation,
        row,
        height,
        r["width"],
        digest(&bin("arc-bake")?)?
    ]);
    let cache_file = cache.join(format!("strips-{:x}.bin", Sha256::digest(key.to_string())));
    if !cache_file.exists() {
        let tmp = tempfile::tempdir_in(cache)?;
        let filter = r["filter"].as_str().context("video filter")?;
        let q = r["intermediate_q"].as_u64().unwrap_or(4);
        run(Command::new("ffmpeg")
            .args([
                "-v",
                "error",
                "-nostdin",
                "-ss",
                &r["start"].to_string(),
                "-t",
                &r["duration"].to_string(),
                "-i",
            ])
            .arg(&input)
            .args([
                "-vf",
                &format!("fps={fps},{filter}"),
                "-q:v",
                &q.to_string(),
            ])
            .arg(tmp.path().join("%07d.jpg")))?;
        let mut frames = fs::read_dir(tmp.path())?
            .map(|f| Ok(f?.file_name().to_string_lossy().to_string()))
            .collect::<io::Result<Vec<_>>>()?;
        frames.sort_unstable();
        let first = frames.first().context("video has no frames")?;
        ensure!(
            image::image_dimensions(tmp.path().join(first))?
                == (serde_json::from_value(r["width"].clone())?, height),
            "unexpected video frame size"
        );
        let mut args = vec![
            "strips.bin".into(),
            "--start-row".into(),
            (row / 16).to_string(),
            "--rotation".into(),
            rotation.to_string(),
            "--quality".into(),
            quality.to_string(),
        ];
        args.extend(frames);
        helper(tmp.path(), "arc-bake", &args)?;
        fs::rename(tmp.path().join("strips.bin"), &cache_file)?;
    }
    fs::copy(cache_file, target)?;
    Ok(())
}

fn screen(p: &Value, base: &Path, dest: &Path, cache: &Path, preview: &Path) -> Result<Value> {
    let mut meta = panel::build(p, base, dest, cache)?;
    let preview_args = [
        "run", "--bundle", ".", "--once", "once.jpg", "--graphs", "7",
    ]
    .map(str::to_owned);
    let checked = if cfg!(target_os = "linux") && cfg!(target_arch = "x86_64") {
        let result = helper(dest, "arc-panel", &["check".into(), ".".into()])?;
        helper(dest, "arc-panel", &preview_args)?;
        result
    } else {
        // linux-run validates and renders in one container.
        helper(dest, "arc-panel", &preview_args)?
    };
    let check: Value = serde_json::from_str(
        checked
            .lines()
            .find(|l| l.starts_with('{'))
            .context("no check result")?,
    )?;
    ensure!(check["ok"] == true, "panel exceeds frame budget: {check}");
    meta.as_object_mut()
        .unwrap()
        .extend(check.as_object().unwrap().clone());
    let frame = dest.join("once.jpg");
    meta["preview_bytes"] = json!(frame.metadata()?.len());
    let hdr = fs::read(dest.join("panel.bin"))?;
    if hdr[17] == 0 {
        fs::rename(frame, preview)?;
    } else {
        let raw = fs::read(&frame)?;
        let word = |i: usize| u16::from_le_bytes([hdr[i], hdr[i + 1]]) as u32;
        let (w, h) = (word(28), word(30));
        ensure!(raw.len() == (w * h * 2) as usize, "invalid raw frame");
        let img = image::RgbImage::from_fn(w, h, |x, y| {
            let i = ((y * w + x) * 2) as usize;
            let bytes = [raw[i], raw[i + 1]];
            let v = if hdr[17] == 2 {
                u16::from_le_bytes(bytes)
            } else {
                u16::from_be_bytes(bytes)
            };
            image::Rgb([
                ((v >> 11) * 255 / 31) as u8,
                ((v >> 5 & 63) * 255 / 63) as u8,
                ((v & 31) * 255 / 31) as u8,
            ])
        });
        let img = if word(18) == 270 {
            image::imageops::rotate90(&img)
        } else {
            image::imageops::rotate270(&img)
        };
        img.save(preview)?;
        fs::remove_file(frame)?;
    }
    Ok(meta)
}

fn main() -> Result<()> {
    let mut args = env::args_os().skip(1);
    let mut file = PathBuf::from(
        args.next()
            .context("usage: arc-compile THEME [--out DIR] [--cache DIR]")?,
    );
    let mut out = PathBuf::from("build/profiles");
    let mut cache = PathBuf::from("build/cache");
    while let Some(k) = args.next() {
        let v = PathBuf::from(args.next().context("missing directory")?);
        if k == "--out" {
            out = v
        } else if k == "--cache" {
            cache = v
        } else {
            bail!("unknown option {k:?}")
        }
    }
    if file.is_dir() {
        file.push("theme.toml")
    }
    let file = asset(&file)?;
    let base = file.parent().context("theme directory")?;
    let name = base
        .file_name()
        .and_then(|s| s.to_str())
        .context("profile name")?;
    ensure!(
        !name.starts_with(['.', '-'])
            && name
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b"._-".contains(&b)),
        "invalid profile name"
    );
    let theme = theme::load(&file)?;
    fs::create_dir_all(&cache)?;
    fs::create_dir_all(out.join(".previews"))?;
    let tmp = tempfile::tempdir_in(&out)?;
    let stage = tmp.path().join("profile");
    fs::create_dir(&stage)?;
    let mut m = json!({"name":name,"theme":file,"built":run(Command::new("date").arg("+%Y-%m-%dT%H:%M:%S"))?.trim()});
    for b in ["arc-panel", "arc-lights"] {
        m["players"][b] = json!(&digest(&bin(b)?)?[..16])
    }
    m["lights"] = lights::build(&theme, &stage.join("lights"))?;
    for (key, suffix) in [("panel", "jpg"), ("strip", "strip.jpg")] {
        let p = &theme[key];
        if key == "panel" {
            if p["kind"] == "off" {
                m[key] = json!({"kind":"off"});
                continue;
            }
            ensure!(p.is_object() && p.get("kind").is_none(), "invalid [panel]");
        } else {
            if p.is_null() || p == false {
                continue;
            }
            ensure!(p["device"].is_object(), "strip must declare its device");
        }
        m[key] =
            screen(p, base, &stage.join(key), &cache, &tmp.path().join(suffix)).context(key)?;
    }
    if let (Some(a), Some(b)) = (m["panel"].get("device"), m["strip"].get("device")) {
        ensure!(
            a["usb"] != b["usb"] || a["reports"] != b["reports"],
            "strip claims the same device as panel"
        )
    }
    let encoded = serde_json::to_string_pretty(&m)?;
    fs::write(stage.join("manifest.json"), &encoded)?;
    let live = out.join(name);
    let old = tmp.path().join("old");
    if live.exists() {
        fs::rename(&live, &old)?
    }
    if let Err(e) = fs::rename(&stage, &live) {
        if old.exists() {
            fs::rename(old, live)?
        }
        return Err(e.into());
    }
    for suffix in ["jpg", "strip.jpg"] {
        let new = tmp.path().join(suffix);
        let dest = out.join(".previews").join(format!("{name}.{suffix}"));
        if new.exists() {
            fs::rename(new, dest)?
        } else if dest.exists() {
            fs::remove_file(dest)?
        }
    }
    let escape = |p: &Path| p.display().to_string().replace(' ', "\\ ");
    let target = escape(&live.join("manifest.json"));
    let paths: Vec<_> = INPUTS.lock().unwrap().iter().map(|p| escape(p)).collect();
    let mut rule = format!(
        "ifneq ($(realpath $(THEMES)/{name}/theme.toml),{})\n.PHONY: force-profile\n{target}: force-profile\nelse\n{target}: {}\n",
        file.display(),
        paths.join(" ")
    );
    for f in paths {
        rule.push_str(&format!("{f}:\n"))
    }
    fs::write(out.join(format!(".{name}.d")), rule + "endif\n")?;
    println!("{encoded}");
    Ok(())
}
