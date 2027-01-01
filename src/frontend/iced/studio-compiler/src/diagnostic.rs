use std::borrow::Cow;
use std::collections::BTreeMap;
use std::fmt::Write;
use std::io::{self, BufRead, BufReader, Write as _};
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicUsize, Ordering};

/// Upper bound on extra source-location messages shared across both child output streams.
const MAX_DIAGNOSTICS: usize = 64;

pub use crate::reader::syntax::{Result, Span};

impl Span {
    /// Serialize the Studio filename, line and column of a source span.
    pub fn json(&self) -> String {
        format!(
            r#"{{"file":{},"line":{},"column":{}}}"#,
            json(&self.file),
            self.line,
            self.column
        )
    }
}

/// Quote a string for use as a JSON value, escaping control characters and delimiters.
pub fn json(value: &str) -> String {
    let mut result = String::from("\"");
    for ch in value.chars() {
        match ch {
            '"' => result.push_str("\\\""),
            '\\' => result.push_str("\\\\"),
            '\n' => result.push_str("\\n"),
            '\r' => result.push_str("\\r"),
            '\t' => result.push_str("\\t"),
            ch if ch.is_control() => write!(result, "\\u{:04x}", ch as u32).unwrap(),
            ch => result.push(ch),
        }
    }
    result.push('"');
    result
}

/// Each entry is one physical line. Keep rustc's original diagnostics and append
/// the origin of the generated statement, including the chain of instantiations.
#[derive(Default)]
pub struct SourceMap {
    /// Generated Rust fragments kept in emission order for later revision.
    rust: Vec<Cow<'static, str>>,
    /// Encoded size of the Rust output including each fragment's trailing newline.
    bytes: usize,
    /// Physical generated lines accounted for, including newlines inside fragments.
    lines: usize,
    /// Serialized mappings from generated lines to source and expansion locations.
    entries: Vec<String>,
    /// Import origins indexed by the file they brought into the project.
    imports: BTreeMap<String, Span>,
}

impl SourceMap {
    /// Initialize an empty output map with the supplied import sites.
    pub fn new<'a>(origins: impl Iterator<Item = (&'a str, &'a Span)>) -> Self {
        Self {
            imports: origins
                .map(|(file, at)| (file.to_owned(), at.clone()))
                .collect(),
            ..Default::default()
        }
    }

    /// Append a fragment, account for its newlines and return the index for in-place revision.
    pub fn line(&mut self, line: impl Into<Cow<'static, str>>) -> usize {
        let line = line.into();
        self.bytes += line.len() + 1;
        self.lines += 1 + line.bytes().filter(|&b| b == b'\n').count();
        self.rust.push(line);
        self.rust.len() - 1
    }

    /// Report current Rust output size in bytes including line terminators.
    pub fn rust_bytes(&self) -> usize {
        self.bytes
    }

    /// Resolve a statement in place without moving any mapped source lines.
    pub fn revise(&mut self, index: usize, edit: impl FnOnce(&str) -> String) {
        let current = &mut self.rust[index];
        let next = edit(current);
        debug_assert_eq!(current.matches('\n').count(), next.matches('\n').count());
        self.bytes = self.bytes - current.len() + next.len();
        *current = Cow::Owned(next);
    }

    /// Associate the next generated line with a Studio span, expansion stack, import origins and
    /// operation kind.
    pub fn mark(&mut self, span: &Span, stack: &[Span], kind: &str) {
        let chain = stack.iter().map(Span::json).collect::<Vec<_>>().join(",");
        let mut location = span.to_string();
        for origin in stack.iter().rev() {
            write!(location, " (from {origin})").unwrap();
        }
        let mut imports = Vec::new();
        let mut source = span.file.as_ref();
        while let Some(at) = self.imports.get(source) {
            imports.push(at.json());
            write!(location, " (from import at {at})").unwrap();
            source = at.file.as_ref();
        }
        self.entries.push(format!(
            r#"{{"generated":{},"kind":{},"source":{},"chain":[{}],"imports":[{}],"location":{}}}"#,
            self.lines + 1,
            json(kind),
            span.json(),
            chain,
            imports.join(","),
            json(&location)
        ));
    }

    /// Consume the buffers and return newline-terminated Rust source alongside its JSON line map.
    pub fn finish(self) -> (String, String) {
        let map = format!(
            "{{\"version\":1,\"file\":\"studio.rs\",\"mappings\":[\n{}\n]}}\n",
            self.entries.join(",\n")
        );
        let mut rust = String::with_capacity(self.bytes);
        for line in self.rust {
            rust.push_str(&line);
            rust.push('\n');
        }
        (rust, map)
    }
}

/// Map text or Cargo JSON spans to the nearest preceding generated marker, excluding the runtime
/// src/studio.rs file.
fn remap<'a>(map: &'a [(usize, &str)], line: &str) -> Option<&'a str> {
    // Cargo JSON reports generated spans separately from rustc's displayed
    // message. Ignore the similarly named handwritten runtime file.
    let number = if let Some((prefix, suffix)) = line.split_once("studio.rs:") {
        if prefix.ends_with("src/") {
            return None;
        }
        suffix.split(':').next()?.parse::<usize>().ok()?
    } else {
        let (prefix, suffix) = line.split_once("studio.rs\"")?;
        if prefix.ends_with("src/") || !prefix.contains("\"file_name\":") {
            return None;
        }
        let (_, suffix) = suffix.split_once("\"line_start\":")?;
        suffix.split(',').next()?.trim().parse().ok()?
    };
    let last = map.partition_point(|(n, _)| *n <= number);
    map.get(last.checked_sub(1)?).map(|entry| entry.1)
}

/// Require a linked compiler error and original Studio location when checking an expected failure.
#[derive(Clone, Copy)]
pub struct Expected<'a> {
    /// Compiler diagnostic identifier required for the primary error.
    code: &'a str,
    /// Expected source location of the mapped diagnostic.
    origin: &'a str,
}

impl<'a> Expected<'a> {
    #[cfg(feature = "compile-fail-tests")]
    pub fn new(code: &'a str, origin: &'a str) -> Result<Self> {
        if code.len() != 5
            || !code.starts_with('E')
            || !code[1..].bytes().all(|d| d.is_ascii_digit())
        {
            return Err("expected a rustc error category (E followed by four digits)".into());
        }
        let mut parts = origin.rsplitn(3, ':');
        for _ in 0..2 {
            if !parts
                .next()
                .is_some_and(|n| n.parse::<usize>().is_ok_and(|n| n > 0))
            {
                return Err("expected a site location FILE:LINE:COLUMN".into());
            }
        }
        if parts.next().is_none_or(str::is_empty) {
            return Err("missing source file".into());
        }
        Ok(Self { code, origin })
    }

    /// A secondary note, a warning, or the next diagnostic's span may never
    /// satisfy the requested primary site error.
    fn matches(&self, line: &str, mapped: Option<&str>, active: &mut bool) -> bool {
        let line = line.trim_start();
        let at = mapped.and_then(|origin| origin.split(" (from ").next()) == Some(self.origin);
        if line.starts_with('{') {
            *active = false;
            // Fixture checks use rustc's human output. A child diagnostic
            // embedded in cargo JSON must never satisfy a primary error.
            return false;
        }
        if line.starts_with("error") || line.starts_with("warning") {
            *active = line.starts_with(&format!("error[{}]:", self.code));
        }
        if line.starts_with("-->") {
            return std::mem::take(active) && at;
        }
        at && line.contains(&format!(": error[{}]:", self.code))
    }
}

/// Forward one child stream byte for byte, reporting bounded Studio locations and tracking an
/// expected match.
fn relay(
    input: impl io::Read,
    mut output: impl io::Write,
    map: &[(usize, &str)],
    count: &AtomicUsize,
    expected: Option<Expected<'_>>,
) -> io::Result<bool> {
    let mut active = false;
    let mut found = false;
    let mut input = BufReader::new(input);
    let mut line = Vec::new();
    while input.read_until(b'\n', &mut line)? != 0 {
        output.write_all(&line)?;
        if let Ok(text) = std::str::from_utf8(&line) {
            let mapped = remap(map, text);
            if let Some(expect) = expected {
                found |= expect.matches(text, mapped, &mut active);
            }
            if let Some(origin) = mapped
                && count.fetch_add(1, Ordering::Relaxed) < MAX_DIAGNOSTICS
            {
                writeln!(io::stderr(), "    = studio source: {origin}")?;
            }
        }
        line.clear();
    }
    output.flush()?;
    Ok(found)
}

/// Run a child with mapped diagnostics. Expected-failure mode requires both a matching diagnostic
/// and an unsuccessful normal exit.
pub fn run_mapped(
    map_path: &Path,
    command: &[String],
    expected: Option<Expected<'_>>,
) -> Result<i32> {
    let (executable, args) = command.split_first().ok_or("missing command after --")?;
    let source = std::fs::read_to_string(map_path)
        .map_err(|err| format!("{}: {err}", map_path.display()))?;
    let mut map = Vec::new();
    for entry in source
        .lines()
        .filter(|line| line.starts_with("{\"generated\":"))
    {
        let (number, fields) = entry["{\"generated\":".len()..]
            .split_once(',')
            .ok_or("invalid source map entry")?;
        let (_, location) = fields
            .rsplit_once("\"location\":\"")
            .ok_or("invalid source map location")?;
        map.push((
            number
                .parse::<usize>()
                .map_err(|_| "invalid source map line")?,
            location
                .trim_end_matches(',')
                .strip_suffix("\"}")
                .ok_or("invalid map record")?,
        ));
    }
    if map.is_empty() {
        return Err(format!("{}: missing source mappings", map_path.display()));
    }
    let mut process = Command::new(executable);
    if expected.is_some() {
        process.env("CARGO_TERM_COLOR", "never");
    }
    let mut child = process
        .args(args)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|err| format!("cannot start {executable}: {err}"))?;
    let stdout = child.stdout.take().unwrap();
    let stderr = child.stderr.take().unwrap();
    let count = AtomicUsize::new(0);
    let streams = std::thread::scope(|scope| -> io::Result<bool> {
        let task = scope.spawn(|| relay(stdout, io::stdout(), &map, &count, expected));
        let errors = relay(stderr, io::stderr(), &map, &count, expected);
        Ok(task.join().unwrap()? | errors?)
    });
    let status = child
        .wait()
        .map_err(|err| format!("waiting for {executable}: {err}"))?;
    let matched = streams.map_err(|err| format!("reading {executable}: {err}"))?;
    if let Some(expected) = expected {
        if matched && !status.success() && status.code().is_some() {
            return Ok(0);
        }
        return Err(format!(
            "expected {} at {} and a failed compile, got {status}",
            expected.code, expected.origin
        ));
    }
    status
        .code()
        .ok_or_else(|| format!("{executable}: {status}"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn expected_failure_matches_only_the_same_primary_diagnostic() {
        let expected = Expected {
            code: "E0609",
            origin: "Card:2:5",
        };
        let mut active = false;
        let span = " --> build/studio.rs:7:12";
        let mapped = Some("Card:2:5 (from App:1:3)");
        assert!(!expected.matches("error[E0609]: missing field", None, &mut active));
        assert!(!expected.matches(span, Some("Card:3:4"), &mut active));
        assert!(!expected.matches(span, mapped, &mut active));
        assert!(!expected.matches("error[E0308]: wrong type", None, &mut active));
        assert!(!expected.matches(span, mapped, &mut active));
        assert!(!expected.matches("error[E0609]: missing field", None, &mut active));
        assert!(expected.matches(span, mapped, &mut active));
        assert!(!expected.matches(span, mapped, &mut active));
    }

    #[test]
    fn maps_follow_generated_lines_without_hiding_unrelated_diagnostics() {
        let map = [(4, "App:3"), (8, "Card:2")];
        assert_eq!(remap(&map, " --> build/studio.rs:7:12"), Some("App:3"));
        assert_eq!(remap(&map, " --> build/studio.rs:8:2"), Some("Card:2"));
        assert_eq!(remap(&map, " --> build/studio.rs:1:2"), None);
        assert_eq!(remap(&map, "   --> src/main.rs:1:2"), None);
        assert_eq!(remap(&map, "   --> src/studio.rs:8:2"), None);
        assert_eq!(
            remap(
                &map,
                r#"{"file_name":"out/studio.rs","line_start":8,"line_end":9}"#
            ),
            Some("Card:2")
        );
        assert_eq!(json("a\t\"💎\"\\\n"), "\"a\\t\\\"💎\\\"\\\\\\n\"");
    }
}
