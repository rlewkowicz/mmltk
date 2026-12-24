mod bindings;
mod cleanup;
mod controller;
mod diagnostic;
mod emit;
mod expression;
mod parser;
mod preview;
mod raster;
#[path = "layout.rs"]
pub mod reader;
mod resolve;
mod style;

use crate::diagnostic::Result;
use crate::resolve::Project;
use std::fs;
use std::io;
use std::os::unix::fs::symlink;
use std::path::{Path, PathBuf};

const OUTPUTS: [&str; 5] = [
    "studio.rs",
    "studio.map.json",
    "studio.inputs.json",
    "studio.rgba",
    "studio.cap",
];
type Publication = Vec<Vec<u8>>;

#[derive(Default)]
struct Options {
    entry: Option<PathBuf>,
    out: Option<PathBuf>,
    assets: Option<PathBuf>,
    mounts: Vec<String>,
    prepare: bool,
}

impl Options {
    fn parse(args: &[String]) -> Result<Self> {
        let mut options = Self::default();
        let mut args = args.iter();
        while let Some(flag) = args.next() {
            if flag == "--prepare" && !options.prepare {
                options.prepare = true;
                continue;
            }
            let value = args
                .next()
                .ok_or_else(|| format!("expected value for {flag}"))?;
            match flag.as_str() {
                "--entry" if options.entry.is_none() => options.entry = Some(value.into()),
                "--out-dir" if options.out.is_none() => options.out = Some(value.into()),
                "--assets" if options.assets.is_none() => options.assets = Some(value.into()),
                "--mount" => options.mounts.push(value.clone()),
                _ => return Err(format!("unknown or repeated option '{flag}'")),
            }
        }
        Ok(options)
    }

    fn compile(&self) -> Result<Publication> {
        let entry = self.entry.as_deref().ok_or("missing --entry")?;
        let project = Project::load(
            entry,
            self.assets.as_deref(),
            &self.mounts,
            self.prepare.then(preview::Draft::default),
        )?;
        let (rust, map, cap) = emit::generate(&project)?;
        let mut files = vec![
            rust.into_bytes(),
            map.into_bytes(),
            project.manifest().into_bytes(),
            project.pixels,
        ];
        files.extend(cap);
        Ok(files)
    }
}

fn unlink(path: &Path) -> io::Result<()> {
    match fs::remove_file(path) {
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(()),
        result => result,
    }
}

fn publish(out: &Path, files: &Publication) -> io::Result<()> {
    let store = out.join(".studio");
    fs::create_dir_all(&store)?;
    let current = store.join("current");
    let changed = OUTPUTS
        .iter()
        .zip(files)
        .any(|(name, content)| fs::read(current.join(name)).as_ref().ok() != Some(content));
    for (i, name) in OUTPUTS.iter().enumerate() {
        let link = out.join(name);
        if i >= files.len() {
            unlink(&link)?;
            continue;
        }
        let target = Path::new(".studio/current").join(name);
        if fs::read_link(&link).ok().as_ref() != Some(&target) {
            unlink(&link)?;
            symlink(target, link)?;
        }
    }
    if !changed {
        return Ok(());
    }
    // Only the private current symlink moves. Every public name follows the
    // same generation and unrelated generated bindings are never touched.
    let slot = if fs::read_link(&current).ok().as_deref() == Some(Path::new("a")) {
        "b"
    } else {
        "a"
    };
    let stage = store.join(slot);
    fs::create_dir_all(&stage)?;
    for (name, content) in OUTPUTS.iter().zip(files) {
        let file = stage.join(name);
        unlink(&file)?;
        fs::write(&file, content)?;
        if fs::read(&file)? != *content {
            return Err(io::Error::other("failed to verify staged output"));
        }
    }
    let next = store.join("next");
    unlink(&next)?;
    symlink(slot, &next)?;
    fs::rename(next, current)
}

fn run(args: &[String]) -> Result<i32> {
    if let [mode, root, host, arguments @ ..] = args
        && mode == "--preview"
    {
        use std::os::unix::process::CommandExt;
        let cap = std::env::current_exe()
            .map_err(|e| e.to_string())?
            .with_file_name("studio.cap");
        let values = preview::resolve(Path::new(root), &cap)?;
        let error = std::process::Command::new(host)
            .args(arguments)
            .env_remove("MMLTK_STUDIO_SITE")
            .env("MMLTK_STUDIO_VALUES", values)
            .exec();
        return Err(format!("cannot start {host}: {error}"));
    }
    if args == ["--cleanup"] {
        return cleanup::run();
    }
    if let [mode, map, options @ ..] = args
        && mode == "--map-errors"
    {
        let (expected, command) = match options {
            [sep, command @ ..] if sep == "--" => (None, command),
            #[cfg(feature = "compile-fail-tests")]
            [expect, code, location, sep, command @ ..]
                if expect == "--expect-error" && sep == "--" =>
            {
                (Some(diagnostic::Expected::new(code, location)?), command)
            }
            _ => return Err("expected --map-errors MAP -- COMMAND".into()),
        };
        return diagnostic::run_mapped(Path::new(map), command, expected);
    }
    if args == ["--help"] || args == ["--reference"] {
        println!(
            "mmltk-studio-compiler --entry FILE --out-dir DIR [--assets DIR] [--mount [owner:]FILE]... [--prepare]\n  --preview /absolute/site HOST [ARGS]...\n  --map-errors MAP -- COMMAND ...\n  --cleanup   Analyze authored snapshots for ./mmltk --cleanup-report frontend\n\n{}",
            resolve::reference()
        );
        return Ok(0);
    }
    let options = Options::parse(args)?;
    let out = options.out.as_deref().ok_or("missing --out-dir")?;
    let io_error = |e| format!("{}: {e}", out.display());
    fs::create_dir_all(out).map_err(io_error)?;
    let lock = fs::File::create(out.join(".studio.lock")).map_err(io_error)?;
    lock.lock().map_err(io_error)?;
    if let Err(error) = options
        .compile()
        .and_then(|files| publish(out, &files).map_err(io_error))
    {
        unlink(&out.join(".studio/current")).map_err(io_error)?;
        for name in OUTPUTS {
            unlink(&out.join(name)).map_err(io_error)?;
        }
        return Err(error);
    }
    Ok(0)
}

fn main() {
    let status = run(&std::env::args().skip(1).collect::<Vec<_>>()).unwrap_or_else(|err| {
        eprintln!("studio: {err}");
        1
    });
    std::process::exit(status);
}
