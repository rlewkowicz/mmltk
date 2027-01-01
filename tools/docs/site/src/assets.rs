use super::*;
use std::process::Command;

/// Stage only files selected by the templates or referenced by a guide.
pub fn stage(source: &Path, destination: &Path) -> Result<()> {
    if !source.symlink_metadata()?.is_file() || source.ancestors().skip(1).any(Path::is_symlink) {
        return Err(format!("Expected regular asset {}", source.display()).into());
    }
    if !destination.exists() {
        fs::copy(source, destination)?;
    }
    Ok(())
}

/// Check each encoder's exit status before linking to its output.
fn encode(command: &mut Command) -> Result<()> {
    let status = command.status()?;
    if !status.success() {
        return Err(format!("Asset encoder {command:?} exited with {status}").into());
    }
    Ok(())
}

/// Keep the original WebP available on click and right-size inline images for the article column.
fn screenshots(root: &Path) -> Result<()> {
    let index = root.join("index.html");
    let mut html = fs::read_to_string(&index)?;
    for entry in fs::read_dir(root.join("docs/screenshots"))? {
        let path = entry?.path();
        if path.extension().is_none_or(|ext| ext != "webp") {
            continue;
        }
        let name = path
            .file_stem()
            .and_then(|s| s.to_str())
            .ok_or("invalid screenshot name")?;
        let original = format!(r#"<img src="/docs/screenshots/{name}.webp""#);
        if !html.contains(&original) {
            continue;
        }
        let imagesize::ImageSize { width, height } = imagesize::size(&path)?;
        let mut variants = Vec::new();
        let mut fallback = String::new();
        for size in [480, 800, 1472] {
            let target = width.min(size);
            let url = format!("docs/screenshots/{name}-{target}.webp");
            encode(
                Command::new("cwebp")
                    .args(["-quiet", "-q", "84", "-m", "5", "-sharp_yuv", "-resize"])
                    .arg(target.to_string())
                    .arg("0")
                    .arg(&path)
                    .arg("-o")
                    .arg(root.join(&url)),
            )?;
            variants.push(format!("/{url} {target}w"));
            if size <= 800 {
                fallback = url;
            }
            if target == width {
                break;
            }
        }
        let priority = if name == "live" {
            r#"fetchpriority="high""#
        } else {
            r#"loading="lazy" decoding="async""#
        };
        let replacement = format!(
            r#"<img src="/{fallback}" width="{width}" height="{height}" srcset="{}" sizes="(max-width: 50rem) calc(100vw - 2.5rem), 46rem" {priority}"#,
            variants.join(", ")
        );
        html = html.replace(&original, &replacement);
    }
    fs::write(index, html)?;
    Ok(())
}

/// Ship one compressed variable font for the English handbook. Other scripts use system fallback.
pub fn optimize(root: &Path) -> Result<()> {
    let font = root.join("assets/inter.ttf");
    encode(
        Command::new("pyftsubset")
            .arg(&font)
            .args([
                "--flavor=woff2",
                "--no-hinting",
                "--layout-features=kern,liga,clig,calt",
                "--unicodes=U+0000-00FF,U+0100-017F,U+2000-206F,U+20AC,U+2122,U+2190-2199,U+2212",
            ])
            .arg(format!(
                "--output-file={}",
                font.with_extension("woff2").display()
            )),
    )?;
    fs::remove_file(font)?;
    screenshots(root)
}
