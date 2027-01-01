//! Check the real site with one isolated, deliberately invalid edit per case.
use std::collections::HashSet;
use std::env;
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::process::{self, Command, Output};
use std::time::{SystemTime, UNIX_EPOCH};

const CASES: &str = include_str!("../../tests/studio/negative/cases.tsv");
const COMPILER: &str = env!("CARGO_BIN_EXE_mmltk-studio-compiler");

struct Scratch(PathBuf);

impl Scratch {
    fn create(target: &Path) -> Self {
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root = target.join(format!("studio-negative-{}-{nonce}", process::id()));
        fs::create_dir(&root).unwrap();
        Self(root)
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn copy_site(source: &Path, destination: &Path) {
    fs::create_dir(destination).unwrap();
    for entry in fs::read_dir(source).unwrap() {
        let file = entry.unwrap();
        let kind = file.file_type().unwrap();
        let copy = destination.join(file.file_name());
        if kind.is_dir() {
            copy_site(&file.path(), &copy);
        } else {
            assert!(kind.is_file(), "expected ordinary source {:?}", file.path());
            fs::copy(file.path(), copy).unwrap();
        }
    }
}

fn relative_file(site: &Path, name: &str) -> PathBuf {
    let path = Path::new(name);
    assert!(
        path.components()
            .all(|part| matches!(part, Component::Normal(_)))
    );
    let file = site.join(path);
    assert!(file.is_file(), "missing fixture input {}", file.display());
    file
}

fn expect_exit(label: &str, output: &Output, code: i32) {
    assert_eq!(
        output.status.code(),
        Some(code),
        "{label}: {}\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[test]
fn studio_negative() {
    let target = PathBuf::from(env::var_os("CARGO_TARGET_DIR").unwrap());
    let entry = PathBuf::from(env::var_os("MMLTK_STUDIO_ENTRY").unwrap());
    let assets = env::var_os("MMLTK_STUDIO_ASSETS").unwrap();
    let mounts = env::var("MMLTK_STUDIO_MOUNTS").unwrap();
    let jobs = env::var("CARGO_BUILD_JOBS")
        .ok()
        .and_then(|s| s.parse::<usize>().ok())
        .unwrap_or(1);
    let temp = Scratch::create(&target);
    let site = temp.0.join("site");
    copy_site(entry.parent().unwrap(), &site);
    let frontend = Path::new(env!("CARGO_MANIFEST_DIR")).parent().unwrap();
    let mut names = HashSet::new();
    let mut stages = HashSet::new();

    for (index, row) in CASES.lines().enumerate() {
        let fields: Vec<_> = row.split('\t').collect();
        let &[
            name,
            stage,
            category,
            source,
            line,
            column,
            edited,
            old,
            new,
        ] = fields.as_slice()
        else {
            panic!("invalid cases.tsv row {}", index + 1)
        };
        assert!(
            fields.iter().all(|value| !value.is_empty()),
            "empty field in {name}"
        );
        assert!(names.insert(name), "duplicate fixture {name}");
        assert_ne!(old, new, "{name}: expected a change");
        let path = relative_file(&site, edited);
        let original = fs::read_to_string(&path).unwrap();
        // An edit can span multiple lines while keeping one TSV row per case.
        let old = old.replace("\\n", "\n");
        let new = new.replace("\\n", "\n");
        assert_eq!(
            original.matches(&old).count(),
            1,
            "{name}: stale or ambiguous edit"
        );
        fs::write(&path, original.replacen(&old, &new, 1)).unwrap();

        let location = format!("{source}:{line}:{column}");
        let diagnostic = fs::read_to_string(relative_file(&site, source)).unwrap();
        let line: usize = line.parse().unwrap();
        let column: usize = column.parse().unwrap();
        assert!(line > 0 && column > 0, "{name}: expected a one-based span");
        let text = diagnostic
            .lines()
            .nth(line - 1)
            .expect("invalid fixture line");
        assert!(column <= text.chars().count() + 1, "{name}: invalid column");

        let generated = temp.0.join(index.to_string());
        let output = Command::new(COMPILER)
            .arg("--prepare")
            .arg("--entry")
            .arg(site.join(entry.file_name().unwrap()))
            .arg("--assets")
            .arg(&assets)
            .args(mounts.split('|').filter(|arg| !arg.is_empty()))
            .arg("--out-dir")
            .arg(&generated)
            .output()
            .unwrap();
        fs::write(path, original).unwrap();
        stages.insert(stage);
        match stage {
            "studio" => {
                expect_exit(name, &output, 1);
                let stderr = String::from_utf8_lossy(&output.stderr);
                let expected = format!("studio: {location}: {category}");
                assert!(
                    stderr.lines().any(|line| line.starts_with(&expected)),
                    "{name}: expected {expected}, got {stderr}"
                );
            }
            "rustc" => {
                expect_exit(name, &output, 0);
                assert!(
                    category.len() == 5
                        && category.starts_with('E')
                        && category[1..].bytes().all(|b| b.is_ascii_digit()),
                    "{name}: invalid Rust code"
                );
                // Both targets read the same immutable edit. Give each Cargo
                // invocation its own reusable cache and part of the job budget.
                let check = |cache: &str, args: &[&str], budget: usize| {
                    let output = Command::new(COMPILER)
                        .current_dir(frontend)
                        .env("CARGO_TARGET_DIR", target.join(cache))
                        .env("CARGO_BUILD_JOBS", budget.to_string())
                        .env("MMLTK_STUDIO_PATH", generated.join("studio.rs"))
                        .arg("--map-errors")
                        .arg(generated.join("studio.map.json"))
                        .args(["--expect-error", category, &location, "--", env!("CARGO")])
                        .args([
                            "check",
                            "--package",
                            "mmltk-browser-app",
                            "--locked",
                            "--frozen",
                            "--color",
                            "never",
                        ])
                        .args(args)
                        .output()
                        .unwrap();
                    expect_exit(&format!("{name} {args:?}"), &output, 0);
                };
                let host = || check("studio-checks", &["--tests"], jobs.div_ceil(2).max(1));
                let wasm = || {
                    check(
                        "studio-wasm-checks",
                        &["--lib", "--target", "wasm32-unknown-unknown"],
                        (jobs / 2).max(1),
                    )
                };
                if jobs > 1 {
                    std::thread::scope(|scope| {
                        scope.spawn(wasm);
                        host();
                    });
                } else {
                    host();
                    wasm();
                }
            }
            _ => panic!("{name}: unknown fixture stage '{stage}'"),
        }
    }
    assert_eq!(stages, HashSet::from(["studio", "rustc"]));
}
