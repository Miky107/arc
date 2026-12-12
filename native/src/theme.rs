use super::*;
use std::collections::HashMap;

fn merge(base: &mut Value, overlay: Value) {
    match (base, overlay) {
        (Value::Object(dst), Value::Object(src)) => {
            for (k, v) in src {
                merge(dst.entry(k).or_insert(Value::Null), v);
            }
        }
        (dst, v) => *dst = v,
    }
}

fn anchor(value: &mut Value, dir: &Path) {
    if let Some(s) = value.as_str() {
        *value = json!(dir.join(s));
    }
}

fn inherit(path: &Path, stack: &mut Vec<PathBuf>) -> Result<Value> {
    let path = asset(path)?;
    ensure!(
        !stack.contains(&path) && stack.len() < 64,
        "cyclic or excessively deep theme inheritance"
    );
    stack.push(path.clone());
    let dir = path.parent().context("theme directory")?;
    let mut data = serde_json::to_value(fs::read_to_string(&path)?.parse::<toml::Table>()?)?;
    let mut parent = match data.as_object_mut().unwrap().remove("extends") {
        Some(v) => inherit(
            &dir.join(v.as_str().context("extends must be a path")?),
            stack,
        )?,
        None => json!({}),
    };
    // Resolve paths at their declaration site, before merging inherited fields.
    for key in ["panel", "strip"] {
        let Some(p) = data.get_mut(key).and_then(Value::as_object_mut) else {
            continue;
        };
        if let Some(d) = p.get_mut("font_dir") {
            anchor(d, dir);
        } else if parent[key]["font_dir"].is_null()
            && let Some(fonts) = p.get_mut("fonts").and_then(Value::as_object_mut)
        {
            for f in fonts.values_mut() {
                if let Some(file) = f.get_mut("file") {
                    anchor(file, dir);
                }
            }
        }
        for section in ["regions", "static", "widgets"] {
            if let Some(rows) = p.get_mut(section).and_then(Value::as_array_mut) {
                for row in rows {
                    for name in ["source", "file", "mark", "last", "head", "reached"] {
                        if let Some(v) = row.get_mut(name) {
                            anchor(v, dir);
                        }
                    }
                }
            }
        }
    }
    stack.pop();
    merge(&mut parent, data);
    Ok(parent)
}

type Vars = HashMap<String, f64>;

fn expr(s: &mut &str, vars: &Vars, min: u8, depth: u8) -> Result<f64> {
    ensure!(depth < 64, "expression too deep");
    *s = s.trim_start();
    let mut n = if let Some(rest) = s.strip_prefix('(') {
        *s = rest;
        let v = expr(s, vars, 0, depth + 1)?;
        *s = s.trim_start().strip_prefix(')').context("missing ')'")?;
        v
    } else if s.starts_with(['+', '-']) {
        let sign = if s.starts_with('-') { -1. } else { 1. };
        *s = &s[1..];
        sign * expr(s, vars, 3, depth + 1)?
    } else {
        let len = s
            .bytes()
            .take_while(|c| c.is_ascii_alphanumeric() || *c == b'_' || *c == b'.')
            .count();
        ensure!(len > 0, "expected a variable or number");
        let word = &s[..len];
        *s = &s[len..];
        if word.starts_with(|c: char| c.is_ascii_digit() || c == '.') {
            word.parse()?
        } else {
            *vars
                .get(word)
                .with_context(|| format!("unknown variable {word}"))?
        }
    };
    loop {
        *s = s.trim_start();
        let Some(op) = ["//", "/", "*", "%", "+", "-"]
            .into_iter()
            .find(|op| s.starts_with(op))
        else {
            break;
        };
        let prec = if matches!(op, "+" | "-") { 1 } else { 2 };
        if prec < min {
            break;
        }
        *s = &s[op.len()..];
        let r = expr(s, vars, prec + 1, depth + 1)?;
        n = match op {
            "+" => n + r,
            "-" => n - r,
            "*" => n * r,
            "/" => n / r,
            "//" => (n / r).floor(),
            _ => n - r * (n / r).floor(),
        };
    }
    ensure!(n.is_finite(), "division by zero or overflow");
    Ok(n)
}

fn expand(v: &mut Value, vars: &Vars) -> Result<()> {
    match v {
        Value::Array(rows) => {
            for x in rows {
                expand(x, vars)?
            }
        }
        Value::Object(map) => {
            for x in map.values_mut() {
                expand(x, vars)?
            }
        }
        Value::String(s) if s.contains("${") => {
            let mut result = String::new();
            let mut rest = s.as_str();
            while let Some((pre, tail)) = rest.split_once("${") {
                let (mut inner, after) = tail.split_once('}').context("unterminated expression")?;
                let n = expr(&mut inner, vars, 0, 0)?;
                ensure!(inner.is_empty(), "unexpected expression suffix {inner}");
                if pre.is_empty() && result.is_empty() && after.is_empty() {
                    *v = if n.fract() == 0. && n.abs() < i64::MAX as f64 {
                        json!(n as i64)
                    } else {
                        json!(n)
                    };
                    return Ok(());
                }
                result.push_str(pre);
                result.push_str(&n.to_string());
                rest = after;
            }
            result.push_str(rest);
            *s = result;
        }
        _ => {}
    }
    Ok(())
}

pub fn load(path: &Path) -> Result<Value> {
    let mut theme = inherit(path, &mut Vec::new())?;
    let mut vars = Vars::new();
    if let Some(mut raw) = theme.as_object_mut().unwrap().remove("vars") {
        for (name, v) in raw.as_object_mut().context("vars must be a table")? {
            ensure!(
                !name.is_empty()
                    && !name.as_bytes()[0].is_ascii_digit()
                    && name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_'),
                "invalid variable {name}"
            );
            expand(v, &vars)?;
            vars.insert(name.clone(), v.as_f64().context("non-numeric variable")?);
        }
    }
    expand(&mut theme, &vars)?;
    Ok(theme)
}

#[test]
fn expressions() {
    let vars = Vars::from([("x".into(), 5.)]);
    let mut v = json!(["${(x + 1)*3//4}", "f=${-x%3}", "${x / 2}"]);
    expand(&mut v, &vars).unwrap();
    assert_eq!(v, json!([4, "f=1", 2.5]));
    for s in ["${-x/0}", "${missing}", "${x()}", "${x!}"] {
        assert!(expand(&mut json!(s), &vars).is_err());
    }
}

#[test]
fn inheritance_and_relative_paths() -> Result<()> {
    let tmp = tempfile::tempdir()?;
    let dir = tmp.path().canonicalize()?;
    fs::create_dir(dir.join("sub"))?;
    let base = dir.join("theme.toml");
    let child = dir.join("sub/theme.toml");
    fs::write(
        &base,
        r#"
        [vars]
        x = 2
        [panel.fonts.title]
        file = "title.ttf"
        size = "${x * 4}"
    "#,
    )?;
    fs::write(
        &child,
        r#"
        extends = "../theme.toml"
        [vars]
        x = 5
        [[panel.regions]]
        source = "clip.mkv"
    "#,
    )?;
    let t = load(&child)?;
    assert_eq!(t["panel"]["fonts"]["title"]["size"], 20);
    assert_eq!(
        t["panel"]["fonts"]["title"]["file"],
        json!(dir.join("title.ttf"))
    );
    assert_eq!(
        t["panel"]["regions"][0]["source"],
        json!(dir.join("sub/clip.mkv"))
    );
    fs::write(base, "extends='sub/theme.toml'")?;
    assert!(load(&child).is_err());
    Ok(())
}
