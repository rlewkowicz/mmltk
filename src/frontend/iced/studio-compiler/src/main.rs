mod bindings;
mod cleanup;
mod controller;
/// Map generated compiler diagnostics back to their template and import sites.
mod diagnostic;
/// Produce typed Rust and original-source mappings for a resolved Studio project.
mod emit;
/// Resolve Studio expressions and their view dependencies and workflow permissions.
mod expression;
/// Read component markup, bindings and controller syntax into the compiler's source tree.
mod parser;
mod preview;
mod raster;
#[path = "layout.rs"]
pub mod reader;
/// Resolve project inputs, mounts and component dependencies before emission.
mod resolve;
mod style;

use crate::diagnostic::Result;
use crate::resolve::Project;
use std::fs;
use std::io;
use std::os::unix::fs::symlink;
use std::path::{Path, PathBuf};

/// Ordered names corresponding to generated output buffers, including optional authoring
/// capabilities.
const OUTPUTS: [&str; 5] = [
    "studio.rs",
    "studio.map.json",
    "studio.inputs.json",
    "studio.rgba",
    "studio.cap",
];
/// Owned output bytes in the same order as the public artifact names.
type Publication = Vec<Vec<u8>>;

/// Gather compiler inputs and publication choices before loading the project.
#[derive(Default)]
struct Options {
    /// Entry template required to construct a project.
    entry: Option<PathBuf>,
    /// Directory receiving the current generation of compiler artifacts.
    out: Option<PathBuf>,
    /// Optional asset root supplied to project resolution.
    assets: Option<PathBuf>,
    /// Requested mount names preserved in command-line order.
    mounts: Vec<String>,
    /// Enable preparation of authoring data and its capability artifact.
    prepare: bool,
}

impl Options {
    /// Read compile flags, accepting repeated mounts and rejecting unknown or duplicate singleton
    /// options.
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

    /// Load the entry and generate source, mapping, input inventory, pixels and optional preview
    /// data in memory.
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

/// Remove one file, treating a missing path as already removed.
fn unlink(path: &Path) -> io::Result<()> {
    match fs::remove_file(path) {
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(()),
        result => result,
    }
}

/// Repair public output links and, when content changes, verify all files in the inactive slot
/// before atomically switching the shared generation link.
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

/// Select help, preview, cleanup, mapped diagnostics or compilation. Serialize publication per
/// directory and withdraw output links on compile or publish failure.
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

/// Return the selected command's status and report a compiler error once on standard error with
/// status one.
fn main() {
    let status = run(&std::env::args().skip(1).collect::<Vec<_>>()).unwrap_or_else(|err| {
        eprintln!("studio: {err}");
        1
    });
    std::process::exit(status);
}
