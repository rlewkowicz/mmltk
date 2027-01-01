use std::fs;
use std::os::unix::fs::symlink;
use std::path::{Path, PathBuf};
use std::process::{Command, Output};
use std::sync::atomic::{AtomicUsize, Ordering};

const COMPILER: &str = env!("CARGO_BIN_EXE_mmltk-studio-compiler");

struct Site(PathBuf);

impl Site {
    fn new() -> Self {
        static SEQUENCE: AtomicUsize = AtomicUsize::new(0);
        let path = std::env::temp_dir().join(format!(
            "studio-{}-{}",
            std::process::id(),
            SEQUENCE.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir(&path).unwrap();
        for dir in ["site", "assets", "out"] {
            fs::create_dir(path.join(dir)).unwrap();
        }
        Self(path)
    }

    fn write(&self, name: &str, contents: &str) {
        let path = self.0.join("site").join(name);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, contents).unwrap();
    }

    fn command(&self) -> Command {
        let mut command = Command::new(COMPILER);
        command.current_dir(&self.0).args([
            "--entry",
            "site/App.studio.html",
            "--assets",
            "assets",
            "--out-dir",
            "out",
        ]);
        command
    }

    fn output(&self, name: &str) -> String {
        fs::read_to_string(self.0.join("out").join(name)).unwrap()
    }

    #[track_caller]
    fn compile_with(&self, command: &mut Command) -> String {
        let output = command.output().unwrap();
        assert!(output.status.success(), "{}", errors(output));
        self.output("studio.rs")
    }

    #[track_caller]
    fn compile(&self) -> String {
        self.compile_with(&mut self.command())
    }

    #[track_caller]
    fn mount(&self, name: &str) -> String {
        self.compile_with(self.command().args(["--mount", name]))
    }

    #[track_caller]
    fn compile_entry(&self, body: &str) -> String {
        self.write("App.studio.html", body);
        self.compile()
    }

    #[track_caller]
    fn absent(&self, name: &str) {
        let path = self.0.join("out").join(name);
        let result = fs::symlink_metadata(&path);
        assert!(
            matches!(&result, Err(e) if e.kind() == std::io::ErrorKind::NotFound),
            "expected {path:?} absent, got {result:?}"
        );
    }

    #[track_caller]
    fn rejection(&self, output: Output, fragment: &str) -> String {
        let code = output.status.code();
        let error = errors(output);
        assert_eq!(
            code,
            Some(1),
            "expected rejection for {fragment:?}, got {error:?}"
        );
        assert!(!error.contains("panicked"), "{error}");
        required(&error, &[fragment]);
        for name in [
            "studio.rs",
            "studio.inputs.json",
            "studio.map.json",
            "studio.rgba",
            "studio.cap",
            ".studio/current",
        ] {
            self.absent(name);
        }
        error
    }

    #[track_caller]
    fn reject(&self, fragment: &str) -> String {
        self.rejection(self.command().output().unwrap(), fragment)
    }

    #[track_caller]
    fn reject_entry(&self, body: &str, fragment: &str) -> String {
        self.write("App.studio.html", body);
        self.reject(fragment)
    }

    fn prepare(&self) -> impl Fn(&Path) -> Output + use<> {
        let out = self.0.join("out");
        let prepared = self.command().arg("--prepare").output().unwrap();
        assert!(prepared.status.success(), "{}", errors(prepared));
        let executable = out.join("mmltk-studio-compiler");
        fs::copy(COMPILER, &executable).unwrap();
        move |dir: &Path| {
            Command::new(&executable)
                .arg("--preview")
                .arg(dir)
                .args(["/usr/bin/printenv", "MMLTK_STUDIO_VALUES"])
                .output()
                .unwrap()
        }
    }

    fn fixture(&self, dir: &str) {
        for entry in fs::read_dir(Path::new("tests").join(dir)).unwrap() {
            let entry = entry.unwrap();
            fs::copy(entry.path(), self.0.join("site").join(entry.file_name())).unwrap();
        }
    }

    fn selector() -> Self {
        let site = Self::new();
        // Keep the entry and compiler outputs private to this test. Bring in
        // the real selector with its own imports and shared style tokens.
        let source = Path::new("../site");
        let target = site.0.join("site");
        fs::create_dir(target.join("components")).unwrap();
        for path in [
            "theme.scss",
            "components/controls.scss",
            "components/Header.studio.html",
            "components/ModelSelector.studio.html",
            "components/ModelPreparation.studio.html",
            "components/Lineage.studio.html",
            "components/OperationProgress.studio.html",
        ] {
            fs::copy(source.join(path), target.join(path)).unwrap();
        }
        site.selector_entry("<ModelSelector weights={weights} />");
        site
    }

    fn selector_entry(&self, body: &str) {
        self.write(
            "App.studio.html",
            &format!(
                r#"<use style="./theme.scss" />
<use component="ModelSelector" from="./components/ModelSelector.studio.html" />
<bindings>input weights: Weights</bindings>
<template>{body}</template>"#
            ),
        );
    }
}

#[track_caller]
fn required(output: &str, fragments: &[&str]) {
    for &text in fragments {
        assert!(output.contains(text), "missing {text:?} in {output:?}");
    }
}

#[track_caller]
fn forbidden(output: &str, fragments: &[&str]) {
    for &text in fragments {
        if let Some(position) = output.find(text) {
            panic!("unexpected {text:?} at {position}");
        }
    }
}

#[track_caller]
fn exact(output: &str, text: &str, count: usize) {
    assert_eq!(
        output.matches(text).count(),
        count,
        "occurrences of {text:?}"
    );
}

#[track_caller]
fn ordered(output: &str, fragments: &[&str]) {
    let mut last = None;
    for &text in fragments {
        let Some(position) = output.find(text) else {
            panic!("missing {text:?}");
        };
        if let Some((previous, index)) = last {
            assert!(
                index < position,
                "{previous:?} at {index} must precede {text:?} at {position}"
            );
        }
        last = Some((text, position));
    }
}

fn errors(output: Output) -> String {
    String::from_utf8(output.stderr).unwrap()
}

impl Drop for Site {
    fn drop(&mut self) {
        fs::remove_dir_all(&self.0).unwrap();
    }
}

#[test]
fn static_template_and_atomic_publication() {
    let site = Site::new();
    site.fixture("simple");
    site.write("../out/application_bindings.rs", "untouched");
    let rust = site.compile();
    required(&rust, &["a.style.gap = 4.0;", "Choose a model"]);
    assert!(!rust.contains(site.0.to_str().unwrap()));
    let link = site.0.join("out/.studio/current");
    let original = fs::read_link(&link).unwrap();
    assert_eq!(site.compile(), rust);
    assert_eq!(fs::read_link(&link).unwrap(), original);
    site.reject_entry(
        r#"<use component="Missing" from="./Missing.studio.html" />
<template><Missing /></template>"#,
        "App.studio.html:1:",
    );
    site.write(
        "Missing.studio.html",
        "<template><span>Recovered</span></template>",
    );
    assert!(site.compile().contains("Recovered"));
    assert_eq!(site.output("application_bindings.rs"), "untouched");
}

#[test]
fn component_scope_fills_defaults_and_styles() {
    let site = Site::new();
    site.write(
        "App.studio.html",
        r#"<use component="Panel" from="./parts/Panel.studio.html" />
<bindings>prop message: Text = "caller"</bindings>
<template>
  <div>
    <Panel part-class:body="compact">
      <span>{message}</span>
      <fill name="foot"><span>Footer</span></fill>
    </Panel>
    <Panel title="Override"><span>Main</span></Panel>
  </div>
</template>
<use style="./tokens.scss" />"#,
    );
    site.write(
        "parts/Panel.studio.html",
        r#"<bindings>
  prop title: Text = "Untitled"
  slot default
  slot foot?
</bindings>
<template>
  <div class="panel" part="body">
    <h2>{title}</h2>
    <slot />
    <slot name="foot" />
  </div>
</template>
<style>.panel { padding: 2px; }</style>"#,
    );
    site.write(
        "tokens.scss",
        "@use \"./palette.scss\"; .compact { gap: $small; }",
    );
    site.write("palette.scss", "$small: 3px;");
    let rust = site.compile();
    for value in ["caller", "Untitled", "Override", "Footer", "Main"] {
        assert_eq!(rust.matches(value).count(), 1);
    }
    exact(&rust, "a.style.gap = 3.0;", 1);
    exact(&rust, "a.style.padding[0] = 2.0;", 2);
    let map = site.output("studio.map.json");
    assert!(map.contains("parts/Panel.studio.html"));
    assert!(map.contains("from App.studio.html"));
    assert!(map.contains("from import at App.studio.html:1:"));
    assert!(map.contains("from App.studio.html:7:"));
    let manifest = site.output("studio.inputs.json");
    assert!(manifest.contains("palette.scss"));
    site.write("palette.scss", "$small: 5px;");
    assert!(site.compile().contains("a.style.gap = 5.0;"));
    assert_ne!(manifest, site.output("studio.inputs.json"));
}

#[test]
fn literal_control_ids_are_unique_per_render_path() {
    let site = Site::new();
    let branches = r#"<if test={true}><span id="state">Ready</span><else><span id="state">Waiting</span></else></if>"#;
    site.compile_entry(&format!("<template>{branches}</template>"));
    for body in [
        format!(r#"{branches}<span id="state">Other</span>"#),
        format!(r#"<div id="state">{branches}</div>"#),
        format!("{branches}{branches}"),
        r#"<if test={false}><span id="state">A</span><span id="state">B</span></if>"#.to_owned(),
    ] {
        site.reject_entry(
            &format!("<template>{body}</template>"),
            "duplicate literal id",
        );
    }
}

#[test]
fn literal_ids_follow_imports_and_the_branch_that_inserts_each_fill() {
    let site = Site::new();
    site.write(
        "Entry.studio.html",
        r#"<template><span id="shared">Entry</span></template>"#,
    );
    site.write(
        "Frame.studio.html",
        r#"<bindings>slot default</bindings><template><div id="frame"><slot /></div></template>"#,
    );
    site.write(
        "Choice.studio.html",
        r#"<use component="Frame" from="Frame.studio.html" />
<bindings>prop primary: Bool slot default slot other</bindings>
<template><Frame><match value={primary}>
  <case value={true}><slot /></case>
  <case value={false}><slot name="other" /></case>
</match></Frame></template>"#,
    );
    let app = |children: &str| {
        format!(
            r#"<use component="Entry" from="Entry.studio.html" />
<use component="Choice" from="Choice.studio.html" />
<bindings>prop open: Bool</bindings>
<template>{children}</template>"#
        )
    };
    let choice = r#"<Choice primary={open}><Entry /><fill name="other"><Entry /></fill></Choice>"#;
    let exclusive = format!("<if test={{open}}>{choice}<else><Entry /></else></if>");
    site.compile_entry(&app(&exclusive));
    site.mount("Entry.studio.html");
    site.compile_entry(&app(
        r#"<Entry /><Choice primary={false}><Entry /><fill name="other">Other</fill></Choice>"#,
    ));

    for body in [
        "<Entry /><Entry />".to_owned(),
        format!(r#"<div id="shared">{choice}</div>"#),
        format!(r#"{exclusive}<div id="frame" />"#),
        choice.replace("<Entry />", r#"<span id="frame">Body</span>"#),
        choice.replace("</fill>", "<Entry /></fill>"),
    ] {
        site.reject_entry(&app(&body), "duplicate literal id");
    }
}

#[test]
fn fixed_props_select_the_reachable_ids_of_each_instance() {
    let site = Site::new();
    site.write(
        "Badge.studio.html",
        r#"<bindings>prop selected: Bool = false derive hidden = !selected</bindings>
<template><if test={!hidden}><span id="active">Active</span></if></template>"#,
    );
    let body = r#"<use component="Badge" from="Badge.studio.html" />
<bindings>prop enabled: Bool</bindings>
<template><Badge selected={true} /><Badge /></template>"#;
    site.compile_entry(body);
    for value in ["true", "enabled"] {
        site.reject_entry(
            &body.replace("<Badge />", &format!("<Badge selected={{{value}}} />")),
            "duplicate literal id 'active'",
        );
    }
}

#[test]
fn invalid_markup_is_located_and_stale_outputs_are_invalidated() {
    let site = Site::new();
    for (body, error) in [
        ("<number label=\"Epochs\" />", "unsupported element"),
        ("<column />", "unsupported element"),
        ("<button id=\"a\" id=\"b\" />", "duplicate attribute"),
        (
            "<input type=\"number\" label=\"Epochs\" />",
            "unknown attribute",
        ),
        ("<button />", "button needs content"),
        ("<div></span>", "expected </div>"),
        ("<span>{std.panic()}</span>", "unsupported expression"),
        (
            r#"<span class="undefined">Text</span>"#,
            "unknown style class",
        ),
        (
            r#"<span class:undefined={true}>Text</span>"#,
            "unknown style class",
        ),
        ("<span>{missing}</span>", "unknown binding"),
        ("<span>{18446744073709551616}</span>", "exact unsigned"),
        ("<hr><span>x</span></hr>", "cannot have children"),
        ("<if test={1}><span>x</span></if>", "expected Bool"),
        (
            "<span id=\"dup\">x</span><div id=\"dup\"/>",
            "duplicate literal id",
        ),
        ("<NoRustFallback />", "explicit import"),
        ("<outlet />", "requires entry routes"),
    ] {
        let error = site.reject_entry(&format!("<template>\n {body}\n</template>"), error);
        assert!(error.contains("App.studio.html:2:"), "{error}");
    }
}

#[test]
fn component_argument_and_slot_errors() {
    let site = Site::new();
    site.write(
        "Panel.studio.html",
        r#"<bindings>prop title: Text slot default</bindings>
<template><span>{title}</span><slot /></template>"#,
    );
    for (call, error) in [
        ("<Panel title=\"A\" />", "missing slot"),
        ("<Panel>text</Panel>", "missing prop"),
        (
            "<Panel title=\"A\" part-class:head=\"x\">x</Panel>",
            "unknown part",
        ),
        (
            "<Panel title=\"A\" id=\"x\">x</Panel>",
            "undeclared argument",
        ),
        (
            "<Panel title=\"A\"><fill name=\"extra\">x</fill></Panel>",
            "unknown or repeated fill",
        ),
        (
            "<Panel title=\"A\">x<fill>y</fill></Panel>",
            "ambiguous default",
        ),
        ("<Panel title={1}>x</Panel>", "expected Text prop"),
    ] {
        site.reject_entry(&format!(
            "<use component=\"Panel\" from=\"./Panel.studio.html\" />\n<template>{call}</template>"
        ), error);
    }
}

#[test]
fn imports_are_canonical_local_acyclic_and_bounded() {
    let site = Site::new();
    site.write("App.studio.html", "<template><span>Text</span></template>");
    site.write("orphan.scss", ".orphan { padding: 1px; }");
    site.reject("orphan site module");
    site.write(
        "App.studio.html",
        "<use style=\"./orphan.scss\" /><template>Text</template>",
    );
    site.write("orphan.scss", "@use \"./orphan.scss\";");
    site.reject("import cycle");
    site.write("orphan.scss", "@use \"../external.scss\";");
    site.write("../external.scss", ".external { gap: 1px; }");
    site.reject("escapes");
    symlink("../external.scss", site.0.join("site/symlink.scss")).unwrap();
    site.write("orphan.scss", "@use \"./symlink.scss\";");
    site.reject("escapes");
    site.reject_entry(&" ".repeat(1_048_577), "input size");
    site.reject_entry(
        &format!("<template>{}</template>", "<div>".repeat(66)),
        "markup nesting",
    );
}

#[test]
fn styles_resolve_per_property_and_refuse_unsupported_syntax() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<template>
<button class="action selected">Run</button></template>
<style>
  @theme light { $accent: #f0f1f2; }
  @theme dark { $accent: #123456; }
  $hover: $accent;
  .action { padding: 4px 8px; &:hover { color: $accent; background: $hover; } }
  .action.selected {
    padding-right: 12px;
    color: secondary;
    border: 1px solid warning;
    border-radius: 6px;
    box-shadow: small;
  }
  .action { padding-right: 10px; }
</style>"#,
    );
    required(&rust, &["a.style.padding[1] = 12.0;"]);
    forbidden(&rust, &["padding[1] = 10.0;"]);
    required(
        &rust,
        &[
            "a.style.paint.color = Paint::Secondary;",
            "a.style.paint.border_color = Paint::Warning;",
            "a.style.decoration.border_width = 1.0;",
            "a.style.decoration.radius = 6.0;",
            "a.style.decoration.shadow = style::Shadow::Small;",
        ],
    );
    forbidden(&rust, &["paint.color = Paint::Rgba"]);
    required(
        &rust,
        &["if _hover { paint.background = Paint::Rgba([240, 241, 242, 255], [18, 52, 86, 255])"],
    );
    for (style, error) in [
        (".a { gap: 2em; }", "nonnegative px"),
        (".a { cursor: red; }", "unknown or misplaced"),
        (".a:focus { gap: 2px; }", "unknown state"),
        (".a:hover { gap: 2px; }", "cannot change layout"),
        (
            ".a:busy:focus-visible { border: 1px solid primary; }",
            "cannot change layout",
        ),
        (
            ".a:invalid:disabled:selected { color: primary; }",
            "incompatible state ':disabled' on <div>",
        ),
        (
            ".a:busy:selected:disabled { color: primary; }",
            "incompatible state ':selected' on <div>",
        ),
        (
            ".a:active:hover { opacity: 0.5; }",
            "pointer and focus states require a button",
        ),
        (".a { color: canvas-text; }", "invalid color"),
        (
            ".a { background: rgba(0.6, 0.1, 0.3, 1); }",
            "invalid color",
        ),
        (".a { color: red !important; }", "unsupported !important"),
        (".a > .b { color: #123456; }", "invalid class"),
        ("$a: $b; $b: $a;", "cyclic"),
        (
            "@theme light { $a: 1px; } @theme dark { $a: 2px; } .a { gap: $a; }",
            "only paint may vary",
        ),
        (
            "@container (min-width: 100px) { .a { gap: 3px; } }",
            "requires equal grid columns",
        ),
        ("@theme dark { $bg: #aaaaaa; }", "missing token"),
        (".a { width: 2vw; }", "nonnegative px"),
        (".a { font-weight: 950; }", "font-weight"),
        (
            ".a { animation: missing 3ms linear 1; }",
            "unknown animation",
        ),
    ] {
        site.reject_entry(
            &format!("<template><div class=\"a\" /></template><style>{style}</style>"),
            error,
        );
    }
}

#[test]
fn interaction_properties_follow_layers_specificity_and_order() {
    let site = Site::new();
    site.write(
        "shared.scss",
        ".a.b:focus-visible:hover { color: danger; border-color: danger; }",
    );
    let rust = site.compile_entry(
        r#"<use style="./shared.scss" />
<template><button class="b a" selected={true} class:armed={true || false}>Run</button></template>
<style>
  .a { border: 1px solid secondary; color: primary; opacity: 0.25; }
  .a:focus-visible:hover { opacity: 1; }
  .a:focus-visible { opacity: 0.5; }
  .a:hover { opacity: 0.75; color: success; }
  .a:selected { color: secondary; }
  .a.armed:selected:active { opacity: 0.9; }
</style>"#,
    );
    required(
        &rust,
        &[
            "if _hover && _focus_visible { paint.color = Paint::Danger;",
            "if _hover && _focus_visible { paint.border_color = Paint::Danger;",
            "a.style.paint.border_color = Paint::Secondary;",
            "let _paint_when0 = a.selected;",
            "((true) || (false)) && (a.selected)",
        ],
    );
    ordered(
        &rust,
        &[
            "if _hover { paint.color = Paint::Success;",
            "if _paint_when0 { paint.color = _base.color;",
            "paint.color = Paint::Danger;",
        ],
    );
    ordered(
        &rust,
        &[
            "if _focus_visible { paint.opacity = 0.5;",
            "if _hover { paint.opacity = 0.75;",
            "if _hover && _focus_visible { paint.opacity = 1.0;",
        ],
    );
}

#[test]
fn nested_state_occurrences_set_specificity_and_capture_only_construction_tests() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>prop tint: OptionalColor</bindings>
<template>
  <button class="a" selected={true} busy={true} invalid={false}
          paint:color={tint} paint:background={tint}>Run</button>
  <div class="notice" busy={true} invalid={false} />
</template>
<style>
  .a {
    &:hover:hover { opacity: 0.25; }
    &:hover { opacity: 0.5; }
    &:active { opacity: 0.75; }
    &:active:focus-visible:hover { background: danger; color: success; }
    &:hover:active:focus-visible { color: primary; }
    &:selected:invalid:busy:selected { &:focus-visible:active { background: warning; } }
  }
  .notice:invalid:busy:busy { visibility: hidden; }
</style>"#,
    );
    ordered(
        &rust,
        &[
            "if _active { paint.opacity = 0.75;",
            "if _hover { paint.opacity = 0.25;",
        ],
    );
    forbidden(&rust, &["paint.opacity = 0.5;"]);
    required(
        &rust,
        &[
            "let _paint_when0 = (a.selected) && (a.invalid) && (a.busy) && (a.selected);",
            "if (a.invalid) && (a.busy) && (a.busy) { a.style.hidden = true;",
            "if _hover && _active && _focus_visible && !_has_data_color { paint.color = Paint::Primary;",
        ],
    );
    forbidden(&rust, &["paint.color = Paint::Success;"]);
    required(
        &rust,
        &[
            "if _hover && _active && _focus_visible && !_has_data_background { paint.background = Paint::Danger;",
            "if _paint_when0 && _active && _focus_visible && !_has_data_background { paint.background = Paint::Warning;",
        ],
    );

    site.reject_entry(&format!(
        "<template><div /></template>\n<style>\n.a {{\n  &{} {{ color: primary; }}\n}}\n</style>",
        ":busy".repeat(32)
    ), "App.studio.html:4:3: selector predicate limit exceeded");
}

#[test]
fn keyframes_require_concrete_colors_at_every_stop_in_each_theme() {
    let site = Site::new();
    let app = r#"<use style="./motion.scss" />
<template><button class="a">Run</button></template>
<style>.a { color: inherit; animation: fade 1000ms linear infinite; }</style>"#;
    site.write("App.studio.html", app);
    let source = r#"$tint: $ink;
@theme light { $ink: #123456; }
@theme dark { $ink: #abcdef; }
@keyframes fade {
  from { color: #000000; }
  50% { color: $tint; }
  to { color: #ffffff; }
}"#;
    site.write("motion.scss", source);
    let rust = site.compile();
    required(
        &rust,
        &[
            "Keyframe::Color(Paint::Rgba([18, 52, 86, 255], [171, 205, 239, 255]))",
            "a.style.paint.color = Paint::Inherit;",
        ],
    );
    site.reject_entry(
        &app.replace("<style>", "<style>$ink: inherit;"),
        "motion.scss:6:9: keyframe color requires a concrete color",
    );
    site.write("App.studio.html", app);
    let background = source
        .replace("color: $tint", "color: #888888")
        .replace("color:", "background:");
    for (color, position) in [("#000000", "5:10"), ("#888888", "6:9"), ("#ffffff", "7:8")] {
        for (alias, theme) in [("#123456", "light"), ("#abcdef", "dark")] {
            site.write(
                "motion.scss",
                &background.replace(color, "$tint").replace(alias, "inherit"),
            );
            site.reject(&format!(
                "motion.scss:{position}: keyframe background requires a concrete color, found 'inherit' in {theme} theme"
            ));
        }
    }
    site.write(
        "motion.scss",
        &source.replace("$tint: $ink", "$tint: inherit"),
    );
    site.reject("motion.scss:6:9: keyframe color requires a concrete color");
}

#[test]
fn checks_controller_execution_paths_before_lowering() {
    let site = Site::new();
    for (body, error) in [
        ("start()", "recursive"),
        ("dispatch data.save\n open = false", "after asynchronous"),
        ("dispatch data.save()\n open = false", "after asynchronous"),
        ("dispatch data.edit(1)\n dispatch data.save", "two owner"),
        (
            "if open { dispatch data.save }\n open = false",
            "after asynchronous",
        ),
        ("restoreFocus(\"invisible\", \"panel\")", "focus target"),
        ("data = true", "assignment requires local state"),
    ] {
        site.reject_entry(
            &format!(
                r#"<bindings>
  input data: Data
  state open: Bool = true
</bindings>
<controller>action start() {{ {body} }}</controller>
<template><button id="panel" on:press={{start()}}>Run</button></template>"#
            ),
            error,
        );
    }
}

#[test]
fn progress_uses_native_appearance_unless_the_track_opts_into_studio() {
    let site = Site::new();
    let source = r#"<template><div>
        <progress value={0.25} />
        <progress class="bar" value={0.75} />
    </div></template><style>.bar { appearance: studio; }</style>"#;
    let rust = site.compile_entry(source);
    required(
        &rust,
        &[
            "Style::initial(Tag::Progress, &a.style, false)",
            "Style::initial(Tag::Progress, &a.style, true)",
        ],
    );
    site.reject_entry(
        &source.replace(
            r#"<progress class="bar" value={0.75} />"#,
            r#"<span class="bar">x</span>"#,
        ),
        "incompatible property 'appearance' on <span>",
    );
}

#[test]
fn selector_borrows_catalog_rows_and_defers_admission_and_focus() {
    let site = Site::selector();
    let rust = site.compile();
    let (view, reducer) = rust.split_once("pub(crate) fn update").unwrap();
    required(
        view,
        &[
            "for row",
            ".identity()",
            "Action::Choose(",
            "a.escape = if _state.open { Some(Action::Dismiss) } else { None }",
            "a.dismiss = Some(Action::Dismiss);",
            ".resolution,",
            "pub(crate) open: bool",
            "fn weights_choose(&mut self, arg0: <PresetCatalogEntry as Identity>::Key)",
        ],
    );
    assert!(!view.contains("owner."));
    required(
        reducer,
        &[
            "owner.weights_choose(arg0)?;",
            "next.open = false;",
            "owner.restore_focus(target, scope)",
        ],
    );
    ordered(reducer, &["weights_choose", "*self = next;"]);
    exact(reducer, "owner.weights_choose(", 1);
    exact(reducer, "owner.weights_browse(", 1);
    site.selector_entry(r#"<div on:dismiss={weights.browse}><span>Menu</span></div>"#);
    site.reject("on:dismiss requires a button followed by a conditional div");
}

#[test]
fn owner_and_view_mounts_keep_their_delivery_contracts_and_source_spans() {
    let site = Site::new();
    site.write("App.studio.html", "<template><div /></template>");
    site.write(
        "Form.studio.html",
        r#"<use component="Pane" from="./Pane.studio.html" />
<bindings>input settings: Settings</bindings>
<template><div><Pane /><Pane /><button on:press={settings.save}>Save</button></div></template>"#,
    );
    site.write(
        "Pane.studio.html",
        r#"<bindings>
  state open: Bool = true
</bindings>
<template><button selected={open} on:press={toggle()}>Details</button></template>
<controller>
  action toggle() { open = !open }
</controller>"#,
    );
    for (mount, owner) in [
        ("Form.studio.html", false),
        ("owner:Form.studio.html", true),
    ] {
        let code = site.mount(mount);
        let form = code.split_once("mod form {").unwrap().1;
        let actions = form
            .split_once("enum Action {")
            .unwrap()
            .1
            .split_once('}')
            .unwrap()
            .0;
        assert!(actions.contains("SettingsSave"));
        assert_eq!(actions.contains("ToggleAt"), owner);
        assert_eq!(form.contains("map_local("), !owner);
        assert_eq!(form.contains("fn update("), owner);
        let map = site.output("studio.map.json");
        for (code, line) in [("pub(crate) fn unmount(", 2), ("ToggleAt", 6)] {
            let generated = site
                .output("studio.rs")
                .lines()
                .position(|l| {
                    l.strip_suffix(',')
                        .is_some_and(|name| name.starts_with(code))
                        || l.contains(&format!("{{ {code}"))
                })
                .unwrap()
                + 1;
            let origin = map
                .lines()
                .find(|l| l.starts_with(&format!("{{\"generated\":{generated},")))
                .unwrap();
            assert!(
                origin.contains(&format!("Pane.studio.html:{line}:3")),
                "{origin}"
            );
            assert!(origin.contains("from Form.studio.html:3:"), "{origin}");
        }
    }
}

#[test]
fn a_local_controller_keeps_each_origin_and_only_owns_the_facts_it_uses() {
    let site = Site::new();
    site.write("App.studio.html", "<template><div /></template>");
    site.write(
        "Form.studio.html",
        r#"<bindings>
  input settings: Settings
  state open: Bool = true
  derive editable = settings.editable
  derive visible = editable && open
</bindings>
<template><div>
  <button on:press={toggle()}>Details</button>
  <if test={visible}><button on:press={settings.save}>Save here</button></if>
  <button on:press={settings.save}>Save all</button>
  <div inert={!open} class:collapsed={!visible}>
    <button disabled={!open} on:press={settings.cancel}>Cancel</button>
  </div>
  <for each={settings.modes} as="mode" key={mode.id}>
    <if test={open || mode.active}>
      <button on:press={settings.choose(typed(U32, mode.id))}>Choose</button>
    </if>
  </for>
</div></template>
<style>.collapsed { visibility: hidden; }</style>
<controller>
  action toggle() { if editable { open = !open } }
</controller>"#,
    );
    let code = site.mount("Form.studio.html");
    let form = code.split_once("mod form {").unwrap().1;
    let (view, mapper) = form.split_once("let deliver = move").unwrap();
    assert!(view.contains("input_settings.editable"));
    assert!(!mapper.contains("input_settings"));
    let (_, repeated) = view.split_once("in (input_settings.modes).iter()").unwrap();
    let (iteration, check) = repeated.split_once("map_local(move").unwrap();
    assert!(iteration.contains(".active"));
    assert!(check.contains("next.open") && check.contains("=> None"));
    assert!(!check.contains(".active") && !mapper.contains(".active"));
    let cancel = mapper
        .split("=> {")
        .find(|arm| arm.contains("Some(self::Action::SettingsCancel)"))
        .unwrap();
    assert!(cancel.contains("next.open") && cancel.contains("return None"));
    assert!(mapper.contains("next.open = !(next.open)"));
    let paths = mapper
        .split("=> {")
        .filter(|arm| arm.contains("Some(self::Action::SettingsSave)"))
        .map(|arm| arm.contains("next.open") && arm.contains("return None"))
        .collect::<Vec<_>>();
    assert_eq!(paths.len(), 2);
    assert!(paths.contains(&true) && paths.contains(&false));
}

#[test]
fn local_state_has_call_site_identity_and_lifetime() {
    let site = Site::new();
    site.write(
        "App.studio.html",
        r#"<use component="Toggle" from="./Toggle.studio.html" />
<template><div><Toggle /><Toggle /></div></template>"#,
    );
    site.write(
        "Toggle.studio.html",
        r#"<template><button selected={open} on:press={toggle()}>Toggle</button></template>
<bindings>state open: Bool = false</bindings>
<controller>action toggle() { open = !open }</controller>"#,
    );
    let rust = site.compile();
    exact(&rust, "pub(crate) open", 2);
    required(&rust, &["Action::ToggleAt", "fn unmount("]);
    site.write(
        "Toggle.studio.html",
        r#"<template><button selected={open} on:press={toggle()}>Toggle</button></template>
<bindings>state retained open: Bool = false</bindings>
<controller>action toggle() { open = !open }</controller>"#,
    );
    assert!(!site.compile().contains("fn unmount("));
}

#[test]
fn native_menu_captions_and_order_are_authored_and_commands_are_typed() {
    let site = Site::new();
    let app = "App.studio.html";
    let frame = |menu: &str| format!("<menu>{menu}</menu><template><div /></template>");
    let copy = r#"<button command="Copy">Copy selected text</button>"#;
    let all = r#"<button command="SelectAll">Select All</button>"#;
    for (first, second, head) in [(copy, all, "Copy"), (all, copy, "SelectAll")] {
        site.write(app, &frame(&format!("{first}{second}")));
        let rust = site.compile();
        let menu = rust.split_once("const MENU:").unwrap().1;
        assert_eq!(menu.matches("MenuCommand::").count(), 2);
        assert!(menu.contains(r#"(MenuCommand::Copy, "Copy selected text")"#));
        assert!(menu.contains(r#"(MenuCommand::SelectAll, "Select All")"#));
        assert!(
            menu.split_once("MenuCommand::")
                .unwrap()
                .1
                .starts_with(head)
        );
    }
    for (source, error) in [
        (format!("{copy}{copy}"), "duplicate menu command"),
        (copy.replace("Copy\"", "Self\""), "menu command"),
        (copy.replace("Copy\"", "Name::Call\""), "menu command"),
        (copy.replace("selected text", "{value}"), "literal"),
        (copy.replace("Copy selected text", ""), "literal caption"),
        (String::new(), "empty <menu>"),
    ] {
        site.write(app, &frame(&source));
        site.reject(error);
    }
}

fn routes(features: &[&str], body: &str) -> String {
    let rows = features.iter().map(|feature| format!(
        r#"<route feature={{FeatureId.{feature}}} label="{feature}" id="navigation.{}" as="page"><span>{{page.name}}</span></route>"#,
        feature.to_lowercase()
    )).collect::<String>();
    format!(
        r#"<bindings>input shell: Workspace</bindings>
<routes>{rows}</routes>
<template><div>
  <for each={{routes}} as="tab" key={{tab.feature}}>
    <button id={{tab.id}} on:press={{shell.select(tab.feature)}}>{{tab.label}}</button>
  </for>
  {body}
</div></template>"#
    )
}

#[test]
fn route_metadata_and_exhaustive_match_share_one_order() {
    let site = Site::new();
    let features = [
        "Train", "Validate", "Predict", "Export", "Live", "Annotate", "Explore",
    ];
    let valid = routes(&features, "<outlet />");
    let rust = site.compile_entry(&valid);
    required(
        &rust,
        &[
            "[Route; crate::generated::FEATURE_ID_VALUES.len()]",
            "match input_shell.active {",
        ],
    );
    let tabs = rust.split("pub(crate) fn view").next().unwrap();
    let mut position = 0;
    for (index, feature) in features.into_iter().enumerate() {
        let next = tabs.find(&format!("FeatureId::{feature}")).unwrap();
        assert!(next > position);
        position = next;
        assert!(tabs.contains(&format!("FeatureId::{feature} => &ROUTES[{index}]")));
        assert_eq!(
            rust.matches(&format!("FeatureId::{feature} => {{")).count(),
            1
        );
    }
    required(&rust, &["Action::ShellSelect(..) => None,"]);
    for (bad, error) in [
        (
            valid.replace("FeatureId.Train", "FeatureId.Live"),
            "duplicate route",
        ),
        (
            valid.replace("navigation.train", "navigation.live"),
            "duplicate navigation id",
        ),
        (
            valid.replace("{FeatureId.Train}", "\"Train\""),
            "FeatureId constant",
        ),
        (
            valid
                .replace("navigation.validate", "navigation.train")
                .replace("{FeatureId.Validate}", "\"Validate\""),
            "duplicate navigation id",
        ),
        (valid.replace("<outlet />", ""), "one <outlet"),
        (
            valid.replace("<outlet />", "<outlet /><outlet />"),
            "one <outlet",
        ),
        (
            valid.replace("{tab.label}", "{page.name}"),
            "unknown binding 'page'",
        ),
        (
            valid.replace("key={tab.feature}", "key={1}"),
            "row identity",
        ),
        (valid.replace("key={tab.feature}", ""), "requires 'key'"),
    ] {
        site.reject_entry(&bad, error);
    }
}

#[test]
fn assets_are_deduplicated_and_rebuild_inputs_include_binary_contents() {
    let site = Site::new();
    site.write("../assets/sample.otf", "font bytes");
    site.write("../assets/first.ttf", "fallback bytes");
    let rust = site.compile_entry(
        r#"<use asset="Font" from="sample.otf" />
<use asset="Shared" from="./sample.otf" />
<use asset="Fallback" from="first.ttf" />
<template><span>Text</span></template>"#,
    );
    exact(&rust, "include_bytes!", 2);
    ordered(&rust, &["/assets/sample.otf", "/assets/first.ttf"]);
    required(&rust, &["FONT_ASSETS: [&[u8]; 2] = [ASSET_0, ASSET_1]"]);
    let first = site.output("studio.inputs.json");
    assert!(first.contains("\"asset\":true"));
    let original_map = site.output("studio.map.json");
    assert_eq!(site.compile(), rust);
    assert_eq!(site.output("studio.inputs.json"), first);
    assert_eq!(site.output("studio.map.json"), original_map);
    site.write("../assets/sample.otf", "new font bytes");
    assert_eq!(site.compile(), rust);
    assert_ne!(site.output("studio.inputs.json"), first);
    fs::rename(
        site.0.join("assets/sample.otf"),
        site.0.join("assets/moved.otf"),
    )
    .unwrap();
    site.reject("App.studio.html:1:");
    site.reject_entry(
        r#"<use asset="Sans" from="moved.otf" />
<use asset="Sans" from="first.ttf" />
<template><span>Text</span></template>"#,
        "duplicate import 'Sans'",
    );
    site.reject_entry(
        r#"<use asset="Sans" from="sample.otf" />
<template><span>Text</span></template>"#,
        "cannot open 'sample.otf'",
    );
    site.write("../outside.otf", "outside");
    symlink("../outside.otf", site.0.join("assets/sample.otf")).unwrap();
    site.reject("escapes");
}

#[test]
fn local_images_publish_once_per_import_and_replace_pixels_atomically() {
    let site = Site::new();
    let asset = |name: &str| site.0.join("assets").join(name);
    let badge = |rgba| {
        image::RgbaImage::from_pixel(2, 1, image::Rgba(rgba))
            .save(asset("badge.png"))
            .unwrap()
    };
    badge([200, 100, 50, 128]);
    image::RgbaImage::from_pixel(1, 1, image::Rgba([9, 18, 27, 255]))
        .save(asset("dot.webp"))
        .unwrap();
    image::RgbImage::from_pixel(1, 2, image::Rgb([127; 3]))
        .save(asset("sample.jpg"))
        .unwrap();
    site.write("../assets/unused.png", "unreachable");
    site.write(
        "App.studio.html",
        r#"<use asset="Badge" from="badge.png" />
<use asset="Dot" from="dot.webp" />
<use asset="Photo" from="sample.jpg" />
<use component="Child" from="Child.studio.html" />
<template><img src={Badge} alt="" /><Child /><img src={Dot} alt="" /><img src={Photo} alt="" /></template>"#,
    );
    site.write(
        "Child.studio.html",
        r#"<use asset="Shared" from="./badge.png" />
<template><img src={Shared} alt="" /></template>"#,
    );
    let current = || fs::read_link(site.0.join("out/.studio/current")).unwrap();
    let pixels = || fs::read(site.0.join("out/studio.rgba")).unwrap();
    let rust = site.compile();
    exact(&rust, "include_bytes!", 1);
    exact(&rust, "img(a, ASSET_0)", 2);
    required(
        &rust,
        &[
            "iced::Size::new(2, 1)",
            "iced::Size::new(1, 2)",
            "FONT_ASSETS: [&[u8]; 0]",
        ],
    );
    let manifest = site.output("studio.inputs.json");
    assert!(!manifest.contains("unused.png"));
    let original = pixels();
    assert_eq!(original.len(), 20);
    assert_eq!(&original[..8], [100, 50, 25, 128].repeat(2));
    assert_eq!(&original[8..12], [9, 18, 27, 255]);
    assert_eq!(&original[12..], [127, 127, 127, 255].repeat(2));
    let published = current();
    assert_eq!(site.compile(), rust);
    assert_eq!(current(), published);
    badge([19, 87, 155, 255]);
    assert_eq!(site.compile(), rust);
    assert_ne!(current(), published);
    assert_ne!(site.output("studio.inputs.json"), manifest);
    let updated = pixels();
    assert_eq!(&updated[..8], [19, 87, 155, 255].repeat(2));
    assert_eq!(&updated[8..], &original[8..]);
    fs::write(site.0.join("out/studio.rgba"), original).unwrap();
    assert_eq!(site.compile(), rust);
    assert_eq!(pixels(), updated);
}

#[test]
fn local_images_require_a_supported_format_and_bounded_decodable_source() {
    let site = Site::new();
    let source = |name| {
        site.write(
            "App.studio.html",
            &format!(
                r#"<use asset="Badge" from="{name}" />
<template><img src={{Badge}} alt="" /></template>"#
            ),
        );
    };
    site.write("../assets/badge.svg", "<svg/>");
    source("badge.svg");
    site.reject("SVG is unsupported");
    source("badge.png");
    site.write("../assets/badge.png", "broken");
    site.reject("App.studio.html:1:25: @assets/badge.png:1:1: invalid local image");
    image::RgbImage::new(8193, 1)
        .save(site.0.join("assets/badge.png"))
        .unwrap();
    site.reject("exceeds decoder limits");
    fs::rename(
        site.0.join("assets/badge.png"),
        site.0.join("assets/badge.jpg"),
    )
    .unwrap();
    source("badge.jpg");
    site.reject("invalid local image");
}

#[test]
fn command_wrapper_reports_site_locations_and_preserves_child_status() {
    let site = Site::new();
    site.fixture("simple");
    let rust = site.compile();
    let line = rust
        .lines()
        .position(|line| line.contains("Choose a model"))
        .unwrap()
        + 1;
    let output = Command::new(COMPILER)
        .current_dir(&site.0)
        .args([
            "--map-errors",
            "out/studio.map.json",
            "--",
            "sh",
            "-c",
            &format!("echo stdout; n=0; while [ $n -lt 80 ]; do echo ' --> build/studio.rs:{line}:1' >&2; n=$((n + 1)); done; exit 17"),
        ])
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(17));
    assert_eq!(output.stdout, b"stdout\n");
    let error = errors(output);
    assert_eq!(error.matches("build/studio.rs:").count(), 80);
    assert_eq!(error.matches("studio source: ").count(), 64);
    assert!(error.contains("App.studio.html:4:"), "{error}");
}

#[test]
fn style_and_component_expansion_have_explicit_limits() {
    let site = Site::new();
    site.reject_entry(
        &format!(
            "<template>Test</template><style>{}</style>",
            ".a { gap: 1px; }".repeat(8193)
        ),
        "rule limit",
    );
    site.write(
        "App.studio.html",
        "<use style=\"./0.scss\" /><template>Test</template>",
    );
    for i in 0..33 {
        site.write(&format!("{i}.scss"), &format!("@use \"./{}.scss\";", i + 1));
    }
    site.reject("import depth");
    let site = Site::new();
    site.write("App.studio.html", "<use component=\"List\" from=\"./List.studio.html\" /><template><List /><List /><List /></template>");
    site.write(
        "List.studio.html",
        &format!("<template>{}</template>", "<hr />".repeat(11000)),
    );
    site.reject("component expansion limit");
}

#[test]
fn bound_fields_share_one_typed_accessor_across_aliases_labels_and_edits() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
    input settings: TrainDraft
    derive raw = settings.workflows.train.request.epochs
    derive epochs = raw
</bindings>
<template><div>
    <label for={fieldId(epochs)}>Epochs</label>
    <input type="number" bind={epochs} id={fieldId(epochs)}
           disabled={!settings.editable} cadence="debounced" />
    <button on:press={reset()}>Reset</button>
</div></template>
<controller>
    action reset() { edit immediate { epochs = 1 } }
</controller>"#,
    );
    let path = "crate::generated::settings_access::field_workflows::field_train::field_request::field_epochs::FIELD";
    assert_eq!(rust.matches(path).count(), 2);
    required(
        &rust,
        &[
            "v1).id.to_string()",
            "number_input(a, v1, EditCadence::Debounced, false, (None, None), Action::Edit)",
            "label::view(a, content,",
            "label::target(control, association, disabled)",
        ],
    );
    forbidden(&rust, &["owner.focus_field"]);
    required(
        &rust,
        &[
            "owner.edit(EditCadence::Immediate,",
            ".edit(1)?",
            "crate::generated::settings_access::FieldEdit",
        ],
    );
    forbidden(&rust, &["settings.workflows."]);
    let rust = site.compile_entry(
        r#"<bindings>input settings: Draft</bindings>
    <template><input type="number" bind={settings.type.snake_case."a-b"."ä"} /></template>"#,
    );
    required(
        &rust,
        &["field_type::field_snake_case::bytes_612d62::bytes_c3a4::FIELD"],
    );
    site.reject_entry(
        r#"<bindings>input data: Data</bindings>
    <template><span>{data."escape()"}</span></template>"#,
        "non-identifier segments require a projected field",
    );
}

#[test]
fn malformed_event_bindings_and_missing_optional_handlers() {
    let site = Site::new();
    site.write(
        "Child.studio.html",
        r#"<bindings>event select?(key: U64)</bindings>
<controller>action choose(value: U64) { emit select(value) }</controller>
<template><button on:press={choose(7)}>Select</button></template>"#,
    );
    let app = |ty: &str, invocation: &str| {
        format!(
            r#"<use component="Child" from="./Child.studio.html" />
<bindings>state retained selected: {ty} = 1</bindings>
<controller>action choose(value: {ty}) {{ selected = value }}</controller>
<template><Child {invocation} /></template>"#
        )
    };
    let handler = "on:select={choose($event)}";
    let rust = site.compile_entry(&app("U64", handler));
    required(&rust, &["next.selected = arg0;"]);
    site.reject_entry(&app("I32", handler), "payload mismatch");
    assert!(
        site.compile_entry(&app("U64", ""))
            .contains("a.press = None;")
    );
}

#[test]
fn key_sites_cover_each_fragment_and_retained_state_has_a_bounded_owner() {
    let site = Site::selector();
    let rust = site.compile();
    required(
        &rust,
        &[
            "div_with(a, children, |layout| keys.mount(layout))",
            ".task).to_owned()",
            ".presetname).to_owned()",
        ],
    );
    site.selector_entry(
        r#"<div><for each={weights.groups} as="group" key={group.task}>
    <ModelSelector weights={weights} />
  </for></div>"#,
    );
    site.reject("retained state in a dynamic list");
}

#[test]
fn workflow_patterns_verify_the_generated_capability_and_keep_keyed_effects_stable() {
    let site = Site::new();
    let source = r#"<bindings>
  input run: WorkflowAction
  derive workflow = run.workflow
  derive save = workflow == FeatureId.Annotate
  derive frame = save ? id("annotation.save") : id(workflow, "primary")
  derive verb = save ? "save" : "start"
  derive label = match workflow {
    Train => "Train", Validate => "Validate", Predict => "Predict",
    Export => "Export", Live => "Live", Annotate => "Save"
  }
</bindings>
<template><div id={frame}>
  <button class:busy={run.busy} id={id(frame, verb)} on:press={run.invoke}>{label}</button>
</div></template>
<style>
  $unit: 2px;
  $period: 2400ms;
  @keyframes perimeter { from { phase: 0; } to { phase: 1; } }
  .busy { padding: $unit 4px; effect: progress-border $unit; animation: perimeter $period linear infinite; }
</style>"#;
    let rust = site.compile_entry(source);
    required(
        &rust,
        &[
            "WorkflowAction::supports(feature)",
            "matches!(feature, FeatureId::Train | FeatureId::Validate",
            "crate::generated::FEATURE_ID_VALUES",
            "FeatureId::Annotate => \"Save\"",
            "a.style.motion = true;",
            "if input_run.busy { a.style.effect_width = 2.0; }",
            "duration_ms: 2400",
        ],
    );
    exact(&rust, "motion.wrap(", 1);
    exact(&rust, "id_segment(", 1);
    required(&rust, &["Action::RunInvoke"]);
    forbidden(&rust, &["trait Controller"]);
    site.reject_entry(
        &source.replace("Validate =>", "FeatureId.Train =>"),
        "duplicate match case",
    );
    site.reject_entry(
        &source.replace("phase: 1", "opacity: 0.1"),
        "compatible keyframes",
    );
    site.reject_entry(
        &source.replace("progress-border $unit", "progress-border -1px"),
        "nonnegative px",
    );
}

#[test]
fn held_events_recheck_current_branches_and_forwarded_slots() {
    let site = Site::new();
    site.write(
        "Panel.studio.html",
        r#"<bindings>
        slot default
        state retained open: Bool = false
    </bindings><template>
      <div><button on:press={toggle()}>Show</button><if test={open}><slot /></if></div>
    </template><controller>action toggle() { open = !open }</controller>"#,
    );
    let rust = site.compile_entry(
        r#"<use component="Panel" from="Panel.studio.html" />
      <bindings>input source: Source</bindings><template>
        <Panel><button on:press={source.active ? source.stop : source.launch}>Apply</button></Panel>
      </template>"#,
    );
    let (_, reducer) = rust.split_once("pub(crate) fn update").unwrap();
    required(
        reducer,
        &[
            "input_source: &Source",
            "if !((next.open) && (input_source.active))",
            "if !((next.open) && !(input_source.active))",
        ],
    );
    assert!(!reducer.contains("input_source.stop"));
    assert!(reducer.contains("owner.source_stop()?;"));
}

#[test]
fn scoped_match_uses_branch_and_alias_facts() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
      input ui: Panel
      derive page = ui.workflow
      derive edit = page == FeatureId.Annotate
    </bindings>
    <template>
      <div><if test={!edit}>
        <match value={page}>
          <case value={FeatureId.Train}>Train</case>
          <case value={FeatureId.Live}>Live</case>
        </match>
      </if></div>
    </template>"#,
    );
    required(
        &rust,
        &[
            "Panel::supports(feature) && !matches!(feature, FeatureId::Annotate)",
            "FeatureId::Live => {",
        ],
    );
}

#[test]
fn invalid_labels_and_input_attributes_are_rejected_before_publication() {
    let site = Site::new();
    for (markup, error) in [
        (r#"<label for="nowhere">Name</label>"#, "exactly one input"),
        (r#"<label>Name</label>"#, "requires 'for'"),
        (
            r#"<input type="number" placeholder="9" />"#,
            "editing attribute",
        ),
        (
            r#"<input type="text" typed-only={true} />"#,
            "editing attribute",
        ),
        (r#"<input type="number" cadence="slow" />"#, "input cadence"),
        (r#"<input type="number" bind={7} />"#, "field path"),
    ] {
        site.reject_entry(&format!("<template>{markup}</template>"), error);
    }
}

#[test]
fn animation_is_attached_to_each_participating_leaf_only() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
  input draft: Draft
  derive pending = draft.busy
</bindings>
<template><div>
  <span class:pending={pending}>Saving</span>
  <input type="text" bind={draft.path} class:pending={pending} placeholder="Path" />
  <span>Plain</span>
</div></template>
<style>
  @keyframes perimeter { 0% { phase: 0; } 100% { phase: 1; } }
  .pending { effect: progress-border; animation: perimeter 2400ms linear infinite; }
</style>"#,
    );
    exact(&rust, "motion::Effect::new(", 2);
    exact(&rust, "a.style.motion = true;", 2);
    exact(&rust, "if v0 { a.style.progress_border = true; }", 2);
    exact(&rust, "motion.wrap(span(", 1);
    exact(&rust, "motion.wrap(text_input(", 1);
    exact(
        &rust,
        "elements.push(flow::Item::text(a.style, content.clone(), span(",
        1,
    );
}

#[test]
fn root_count_follows_named_and_forwarded_slots_without_extra_layout_widgets() {
    let site = Site::new();
    site.write(
        "Panel.studio.html",
        r#"<bindings>slot default slot hint?</bindings>
      <template><slot /><slot name="hint" /></template>"#,
    );
    let mount = |footer: &str| {
        format!(
            r#"<use component="Panel" from="Panel.studio.html" />
       <template><Panel><div class="body"><span>Inherited</span>Text</div>{footer}</Panel></template>
       <style>.body {{ font-size: 13px; line-height: 16px; }}</style>"#
        )
    };
    let rust = site.compile_entry(&mount(""));
    required(
        &rust,
        &[
            "-> Element<'a, Action>",
            "Style::initial(Tag::Span, &a.style, false)",
            "Style::initial(Tag::Text, &a.style, false)",
            "a.style.font_size = 13.0;",
            "a.style.line_height = 16.0;",
        ],
    );
    exact(&rust, "div(a, children)", 1);
    required(&rust, &["child = div(a, children);"]);
    exact(&rust, "Vec::with_capacity(2)", 1);
    let rust = site.compile_entry(&mount(r#"<fill name="hint">Other</fill>"#));
    required(&rust, &["-> Vec<Element<'a, Action>>"]);
    exact(&rust, "Vec::with_capacity(2)", 2);
    site.write(
        "Panel.studio.html",
        r#"<bindings>slot default slot hint?</bindings>
        <template><slot /><button><slot name="hint" /></button></template>"#,
    );
    site.reject_entry(&mount(""), "button needs content after slot expansion");
    site.write(
        "Panel.studio.html",
        r#"<bindings>slot default slot hint?</bindings>
        <template><slot /><div><slot name="hint" /></div></template>"#,
    );
    assert!(
        site.compile()
            .contains("let elements: Vec<flow::Item<'_, Action>> = Vec::new();")
    );
}

#[test]
fn workflow_access_is_proven_at_the_operation_in_the_current_page_scope() {
    let site = Site::selector();
    let rust = site.compile();
    required(
        &rust,
        &["Weights::supports(feature) && !matches!(feature, FeatureId::Live)"],
    );
    for operation in ["browse", "prepare", "stop"] {
        assert!(rust.contains(&format!("Weights::supports_{operation}(feature)")));
    }
    let site = Site::new();
    site.write(
        "Run.studio.html",
        r#"<bindings>input run: WorkflowAction</bindings>
        <template><button on:press={run.invoke}>{id(run.workflow)}</button></template>"#,
    );
    let router = routes(&["Train", "Explore"], "<outlet />")
        .replace("<span>{page.name}</span>", "<Run run={page.run} />");
    let rust = site.compile_entry(&format!(
        r#"<use component="Run" from="Run.studio.html" />{router}"#
    ));
    required(
        &rust,
        &[
            "WorkflowAction::supports(FeatureId::Train)",
            "WorkflowAction::supports(FeatureId::Explore)",
        ],
    );
    forbidden(&rust, &["supports_invoke"]);
    exact(
        &rust,
        "fn workflow_action_invoke(&mut self, arg0: FeatureId)",
        1,
    );
    required(
        &rust,
        &[
            "Action::TrainWorkflowActionInvoke => Some(FeatureId::Train)",
            "owner.workflow_action_invoke(FeatureId::Explore)?;",
        ],
    );
    assert!(
        site.output("studio.map.json")
            .contains("\"kind\":\"operation scope\"")
    );
}

#[test]
fn independent_layout_uses_the_callers_borrowed_element_and_message_type() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
        prop frame: Id
        prop title: Text
        slot default
        slot options?
    </bindings>
    <template>
      <div id={frame}><h2>{title}</h2><slot /><slot name="options" /></div>
    </template>"#,
    );
    required(
        &rust,
        &[
            "fn view<'a, M: Clone + 'a>(prop_frame: String, prop_title: String, slot_default: Element<'a, M>, slot_options: Option<Element<'a, M>>) -> Element<'a, M>",
            "elements.push(flow::Item::native(slot_default));",
            "elements.extend(slot_options.map(flow::Item::native));",
            "if slot_options.is_some() {",
            "keys.slots(layout)",
        ],
    );
    forbidden(&rust, &["Action", "State", "'static"]);
}

#[test]
fn checkbox_yields_an_owned_boolean_and_direct_owner_press() {
    let site = Site::new();
    let markup = r#"<bindings>
      input continuation: Continuation
      derive scratch = continuation.scratch
    </bindings>
    <template><div>
      <input type="checkbox" label="From scratch" checked={scratch}
             disabled={!continuation.editable} on:change={continuation.fromScratch($event)} />
      <button on:press={continuation.transfer}>Transfer</button>
      <button on:press={continuation.resume}>Resume</button>
    </div></template>"#;
    let rust = site.compile_entry(markup);
    required(
        &rust,
        &[
            "checkbox(a, (\"From scratch\").to_string(), v0, Action::ContinuationFromScratch)",
            "ContinuationFromScratch(bool),",
            "Action::ContinuationTransfer",
            "Action::ContinuationResume",
        ],
    );
    forbidden(&rust, &["Controller"]);
    for (bad, error) in [
        (
            markup.replace("$event", "true"),
            "requires one $event argument",
        ),
        (
            markup.replace("checked={scratch}", ""),
            "requires 'checked'",
        ),
        (
            markup.replace("checked={scratch}", "checked={1}"),
            "expected Bool",
        ),
        (
            markup.replace("checked={scratch}", "checked={scratch} bind={scratch}"),
            "unknown attribute",
        ),
    ] {
        site.reject_entry(&bad, error);
    }
}

#[test]
fn keyed_projection_preserves_each_owned_segment_and_borrows_native_props() {
    let site = Site::new();
    site.write(
        "Item.studio.html",
        r#"<bindings>prop source: Entry</bindings>
        <template><span>{source.path}</span></template>"#,
    );
    let rust = site.compile_entry(
        r#"<bindings>input output: Output</bindings>
        <use component="Item" from="./Item.studio.html" />
        <template><div>
            <for each={output.artifacts} as="item" key={key(item.path, item.index)}>
                <Item source={item} />
            </for>
        </div></template>"#,
    );
    required(
        &rust,
        &[
            "((row0.path).to_owned(), (row0.index).to_owned())",
            "let v1 = row0;",
        ],
    );
    forbidden(&rust, &["row0.clone()"]);
}

#[test]
fn page_projection_has_a_checked_type_even_without_reads() {
    let site = Site::new();
    site.write(
        "Launch.studio.html",
        r#"<bindings>input request: Invocation</bindings>
        <template><button on:press={request.invoke}>Start</button></template>"#,
    );
    let router = routes(&["Train", "Explore"], "<outlet />").replace(
        "<span>{page.name}</span>",
        "<Launch request={page.start} />",
    );
    let source = format!(r#"<use component="Launch" from="Launch.studio.html" />{router}"#);
    let rust = site.compile_entry(&source);
    exact(&rust, ": &Invocation = &(_page", 2);
    required(
        &rust,
        &[
            "require_global(input_shell);",
            "Invocation::supports(FeatureId::Explore)",
            "input_shell.active == FeatureId::Train",
        ],
    );
    site.reject_entry(
        r#"<use component="Launch" from="Launch.studio.html" />
        <bindings>prop row: Row</bindings>
        <template><Launch request={row.start} /></template>"#,
        "an input requires an owner capability",
    );
}

#[test]
fn operations_are_checked_per_call_and_dispatch_even_without_workflow_markup() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>input model: Weights</bindings>
        <template>
          <button on:press={model.prepare}>Prepare</button>
          <button on:press={stop()}>Stop</button>
        </template>
        <controller>action stop() { dispatch model.stop }</controller>"#,
    );
    required(
        &rust,
        &[
            "Weights::supports_prepare(feature)",
            "Weights::supports_stop(feature)",
        ],
    );
    let rust = site.compile_entry(
        r#"<bindings>input model: Weights derive live = model.workflow == FeatureId.Live</bindings>
        <template>
          <if test={!live}>
            <button on:press={start()}>First</button>
            <else><button on:press={start()}>Second</button></else>
          </if>
        </template>
        <controller>action start() { dispatch model.prepare() }</controller>"#,
    );
    exact(&rust, "Weights::supports_prepare(feature)", 2);
    required(
        &rust,
        &[
            "&& matches!(feature, FeatureId::Live)",
            "&& !matches!(feature, FeatureId::Live)",
        ],
    );
}

#[test]
fn optional_global_projection_keeps_typed_presses_and_escaped_text() {
    let site = Site::new();
    site.write(
        "Transfer.studio.html",
        r#"<bindings>global options: Options</bindings>
        <template><button on:press={options.pick(typed(FeatureId, options.feature))}>Pick</button></template>"#,
    );
    let rust = site.compile_entry(
        r#"<use component="Transfer" from="Transfer.studio.html" />
        <bindings>global session: Inspection</bindings>
        <template><div>
          <if let="info" value={session.info}>
            <span>{debug(info.usb)}{"\n"}{debug(info.desktop)}</span>
            <button on:press={session.setup(SetupAction.Check)}>Check</button>
            <for each={info.rows} as="row" key={row.id}>
              <Transfer options={row.options} />
              <button on:press={session.edit(typed(Edit, row.edit))}>Edit</button>
            </for>
            <else><span>Loading</span></else>
          </if>
        </div></template>"#,
    );
    required(
        &rust,
        &[
            "require_global(input_session);",
            "if let Some(_present",
            r#"format!("{:?}", _present"#,
            r#""\n""#,
            "SessionSetup(SetupAction),",
            "SessionEdit(Edit),",
            "RowOptionsPick(FeatureId),",
        ],
    );
    forbidden(&rust, &["supports_", "trait Controller"]);
}

#[test]
fn disabled_styles_follow_actual_widget_availability() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>input draft: Draft</bindings>
        <template>
            <button class="control" on:press={draft.available ? draft.save : none}>Save</button>
            <button class="control">Unavailable</button>
            <input type="number" class="control" bind={draft.count} />
            <input type="checkbox" class="control" checked={true} label="Flag"
                   disabled={!draft.editable} on:change={draft.flag($event)} />
        </template>
        <style>.control:disabled { width: 96px; }</style>"#,
    );
    exact(&rust, "a.disabled |= a.press.is_none();", 2);
    required(&rust, &["a.disabled |= !input_field.editable;"]);
    exact(&rust, "field_count::FIELD", 1);
    exact(&rust, "if a.disabled { a.style.width", 4);
    ordered(&rust, &["a.press = if", "a.disabled |="]);
    required(&rust, &["Draft::supports_flag(feature)"]);
}

#[test]
fn nested_generic_slots_keep_ids_and_pinned_regions_outside_the_scroller() {
    let site = Site::new();
    site.write(
        "Shell.studio.html",
        r#"<bindings>prop frame: Id slot default slot foot?</bindings>
        <template><div class="panel" id={frame}>
            <div class="scroller"><slot /></div><slot name="foot" />
        </div></template>
        <style>.panel { height: 100%; } .scroller { height: 1fr; overflow-y: auto; }</style>"#,
    );
    let rust = site.compile_entry(
        r#"<use component="Shell" from="Shell.studio.html" />
        <bindings>prop frame: Id slot elements slot a?</bindings>
        <template><Shell frame={frame}>
          <h2 id={id(frame, "title")} title="Hint">Title</h2><slot name="elements" />
          <fill name="foot"><div class="bar"><slot name="a" /></div></fill>
        </Shell></template>
        <style>.bar { display: flex; height: 48px; }</style>"#,
    );
    required(
        &rust,
        &[
            "slot_elements: Element<'a, M>",
            "slot_a: Option<Element<'a, M>>",
            "AsRef::<str>::as_ref(&(v0))",
            "element::annotate(span(",
            "annotation_id, annotation_title",
            "a.style.height = iced::Length::FillPortion(1);",
        ],
    );
    ordered(
        &rust,
        &[
            "elements.push(flow::Item::native(slot_elements))",
            "elements.extend(slot_a.map(flow::Item::native))",
        ],
    );
    forbidden(&rust, &["'static"]);
}

#[test]
fn slot_forwarding_preserves_keyed_rows_at_the_direct_layout() {
    let site = Site::new();
    site.write(
        "Body.studio.html",
        r#"<bindings>slot default</bindings><template><div><slot /></div></template>"#,
    );
    site.write(
        "Wrap.studio.html",
        r#"<use component="Body" from="Body.studio.html" />
        <bindings>slot default</bindings><template><Body><slot /></Body></template>"#,
    );
    let rust = site.compile_entry(
        r#"<use component="Wrap" from="Wrap.studio.html" />
        <bindings>input data: Data</bindings>
        <template><Wrap><for each={data.values} as="row" key={row.key}>
            <span>{row.name}</span>
        </for></Wrap></template>"#,
    );
    exact(&rust, "keys.mount(", 1);
    required(&rust, &["(row0.key).to_owned()"]);
}

#[test]
fn stack_measures_one_base_and_scroll_rejects_only_unbounded_expansion() {
    let site = Site::new();
    let document = |body: &str| {
        format!(
            r#"<template>{body}</template><style>
        .stack {{ position: relative; }}
        .layer {{ position: absolute; inset: 0; }}
        .row {{ display: flex; overflow-x: auto; }}
        .column {{ overflow-y: auto; }}
        .viewport {{ width: 300px; max-height: 120px; }}
        .fill {{ width: 100%; height: 1fr; }}
        .orphan {{ inset: 0; }}
        </style>"#
        )
    };
    let rust = site.compile_entry(&document(r#"<div class="stack">
          <div class="column"><div class="viewport"><div class="fill" /></div></div>
          <if test={true}><div class="layer row"><div class="viewport"><div class="fill" /></div></div></if>
        </div>"#));
    required(
        &rust,
        &["a.style.stack = true;", "a.style.absolute = true;"],
    );
    for (body, error) in [
        (
            r#"<div class="row"><div class="fill" /></div>"#,
            "unbounded width",
        ),
        (
            r#"<div class="column"><div><div class="fill" /></div></div>"#,
            "unbounded height",
        ),
        (r#"<div class="stack" />"#, "one measured base"),
        (
            r#"<div class="stack"><div /><div /></div>"#,
            "one measured base",
        ),
        (
            r#"<div class="stack"><div class="layer" /></div>"#,
            "one measured base",
        ),
        (
            r#"<div class="stack"><if test={true}><div /></if></div>"#,
            "always be present",
        ),
        (r#"<div class="layer" />"#, "relative parent"),
        (r#"<div class="orphan" />"#, "specified together"),
        (r#"<div class="layer fill" />"#, "inset already determines"),
    ] {
        site.reject_entry(&document(body), error);
    }
}

#[test]
fn primitive_attributes_have_a_concrete_target() {
    let site = Site::new();
    site.write(
        "App.studio.html",
        r#"<template><button><img src={Icon.Disclosure(false)} alt="Open" /></button></template>"#,
    );
    assert!(
        site.compile()
            .contains("accessible_name: Some((\"Open\").to_string())")
    );
    for (body, error) in [
        (r#"<span inert={true}>x</span>"#, "unknown attribute"),
        (r#"<button reveal={true}>x</button>"#, "unknown attribute"),
        (r#"<div reveal={true} />"#, "requires 'id'"),
        (r#"<span invalid={true}>x</span>"#, "matching :invalid"),
        (
            r#"<span paint:background={none}>x</span>"#,
            "data paint target",
        ),
        (
            r#"<img src={Icon.Disclosure(true)} alt="Open" />"#,
            "icon-only button",
        ),
        (
            r#"<button><img src={Icon.Disclosure(true)} alt="Open" />x</button>"#,
            "icon-only button",
        ),
    ] {
        site.reject_entry(&format!("<template>{body}</template>"), error);
    }
    for (tag, style, error) in [
        ("span", "padding: 4px", "incompatible property"),
        ("button", "overflow-y: auto", "incompatible property"),
        (
            "div",
            "&:disabled { color: secondary; }",
            "incompatible state",
        ),
        ("span", "&:hover { color: secondary; }", "require a button"),
    ] {
        site.reject_entry(
            &format!(
                r#"<template><{tag} class="c">x</{tag}></template><style>.c {{ {style} }}</style>"#
            ),
            error,
        );
    }
}

#[test]
fn single_page_operations_share_one_checked_owner() {
    let site = Site::new();
    site.write(
        "Panel.studio.html",
        r#"<bindings>page editor: Editor</bindings>
        <template><div>
          <button on:press={editor.clear}>Clear</button>
          <input type="number" value-type="F64" value={editor.rate} constraint={editor.rateLimit}
                 on:change={editor.set(typed(Usize, 3), $event)} />
        </div></template>"#,
    );
    let router = routes(&["Train", "Explore"], "<outlet />")
        .replace("<span>{page.name}</span>", "<Panel editor={page.editor} />");
    let rust = site.compile_entry(&format!(
        r#"<use component="Panel" from="Panel.studio.html" />{router}"#
    ));
    exact(&rust, "<Editor as Page>::FEATURE", 2);
    required(
        &rust,
        &[
            "matches!(<Editor as Page>::FEATURE, FeatureId::Explore)",
            "TrainEditorSet(usize, f64)",
            "let captured_0 = 3;",
            "move |event| Action::TrainEditorSet(Clone::clone(&captured_0), event)",
        ],
    );
    forbidden(&rust, &["supports_clear"]);
}

#[test]
fn direct_controls_type_the_event_and_submit_only_on_delivery() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>global form: Form</bindings>
        <template><div>
            <input type="number" value={form.value} typed-only={true} class="numeric"
                min={form.minimum} max={form.maximum} on:submit={form.commit}
                on:change={form.adjust(typed(Adjustment, form.setting), $event)} />
            <input type="range" value={form.value} min={form.minimum} max={form.maximum}
                step={0.01} on:change={form.slide($event)} on:release={form.release} />
            <input type="text" value={form.path} placeholder={form.prompt} disabled={!form.editable}
                on:change={form.edit($event)} on:submit={form.navigate(typed(Text, form.path))} />
            <input type="number" value={form.delay} constraint={form.delayConstraint}
                value-type="I32" on:change={form.delayChanged($event)} />
            <span>{fixed(form.value, 2)}</span>
        </div></template>
        <style>.numeric { width: 100%; padding: 2px 5px; }</style>"#,
    );
    for fragment in [
        "FormAdjust(Adjustment, f32)",
        "FormDelayChanged(i32)",
        "FormSlide(f32)",
        "FormEdit(String)",
        "FormNavigate(String)",
        "a.style.padding[1] = 5.0;",
        "scalar_input(a, input_form.value, (input_form.minimum)..=(input_form.maximum), None, true",
        "range_input(a, input_form.value, (input_form.minimum)..=(input_form.maximum), Some(0.01)",
        "input_form.release.then_some(Action::FormRelease)",
        "constrained_input(a, input_form.delay, input_form.delay_constraint",
        "AsRef::<str>::as_ref(&(input_form.prompt))",
        "format!(\"{:.2}\", input_form.value)",
    ] {
        assert!(rust.contains(fragment), "missing {fragment}");
    }
    forbidden(&rust, &["trait Controller"]);
}

#[test]
fn read_only_draft_fields_keep_projection_through_owner_and_leaf_aliases() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
          page settings: PredictDraft
          global panel: Panel
          derive owner = settings
          derive calibration = owner.workflows.predict.request.deployment.calibration
          derive raw = owner.workflows.predict.request.deployment.calibration.path
          derive path = raw
          derive available = owner.editable
          derive row = panel.current
        </bindings>
        <template><div>
          <if test={available && calibration.present}><span>{path.value}</span></if>
          <if test={row.present}><span>{row.value}</span></if>
        </div></template>"#,
    );
    exact(&rust, ".bind(crate::generated::settings_access::", 2);
    required(
        &rust,
        &[
            "field_deployment::field_calibration::FIELD",
            "field_calibration::field_path::FIELD",
            "v1.present()",
            "v3.value()",
            "v0.editable",
            "v5.present",
            "v5.value",
        ],
    );
    forbidden(&rust, &["v0.workflows"]);
}

#[test]
fn bound_checkbox_and_paired_numeric_limits_use_the_same_native_aliases() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>
          input draft: TrainDraft
          derive low = draft.settings.minimum
          derive high = draft.settings.maximum
        </bindings>
        <template><div>
          <input type="checkbox" label="Enabled" focusable={false} bind={draft.settings.enabled} />
          <input type="number" bind={low} max={high.value} typed-only={true} />
          <input type="number" bind={high} min={low.value} typed-only={true} />
        </div></template>"#,
    );
    exact(&rust, "field_minimum::FIELD", 1);
    exact(&rust, "field_maximum::FIELD", 1);
    required(
        &rust,
        &[
            "checkbox_input(a, input_draft.bind(",
            "a.focusable = false;",
            "(None, Some(*(v1.value())))",
            "(Some(*(v0.value())), None)",
        ],
    );
    forbidden(&rust, &[" as f64"]);
}

#[test]
fn measured_attributes_and_equal_branch_arity_keep_one_root() {
    let site = Site::new();
    let source = r#"<bindings>global frame: Frame</bindings>
        <template>
          <if let="data" value={frame.current}>
            <div width={data.side} height={data.available} gap={data.gap} max-width={data.limit}
                 optional-id={frame.scope}>
              <span class="line" font-size={frame.font} hint-for={data.target}>{data.name}</span>
              <div reveal={data.open} id="details" animate-resize={false} />
            </div>
            <else><div>Waiting</div></else>
          </if>
        </template>
        <style>.line { user-select: text; }</style>"#;
    let rust = site.compile_entry(source);
    required(&rust, &["-> Element<'a, Action>"]);
    for fragment in [
        "a.style.width = iced::Length::Fixed(_present0.side)",
        "a.style.height = iced::Length::Fixed(_present0.available)",
        "a.style.max_width = _present0.limit",
        "a.style.gap = _present0.gap",
        "a.id = (input_frame.scope).as_ref()",
        "a.style.font_size = input_frame.font",
        "a.hint_for = Some((_present0.target).to_string());",
        "a.animate_resize = false;",
    ] {
        assert!(rust.contains(fragment), "missing {fragment}");
    }
    site.reject_entry(
        &source.replace("user-select: text", "font-size: 18px; user-select: text"),
        "also supplied by CSS",
    );
    site.reject_entry(
        &source.replace("user-select: text", "color: secondary"),
        "hint-for requires selectable",
    );
}

#[test]
fn each_input_has_one_edit_source_and_a_valid_value_contract() {
    let site = Site::new();
    for (attrs, error) in [
        (
            r#"type="text" value={x} bind={draft.path}"#,
            "unknown attribute",
        ),
        (
            r#"type="number" value={x} on:change={a($event)}"#,
            "requires 'min'",
        ),
        (
            r#"type="number" value={x} min={0} on:change={a($event)}"#,
            "requires 'max'",
        ),
        (
            r#"type="range" value={x} max={1.0} on:change={a($event)}"#,
            "requires 'min'",
        ),
        (
            r#"type="radio" id="option" label="Option" checked={true}"#,
            "requires 'on:press'",
        ),
        (
            r#"type="text" bind={draft.path} cadence="delayed""#,
            "unsupported input cadence",
        ),
        (
            r#"type="range" value={x} min={0.0} max={1.0} step={0} on:change={a($event)}"#,
            "step must be positive",
        ),
        (
            r#"type="number" value={x} value-type="Bool" on:change={a($event)}"#,
            "numeric value type",
        ),
        (
            r#"type="number" value={x} step={1} constraint={draft.limit} on:change={a($event)}"#,
            "own step",
        ),
        (
            r#"type="checkbox" label="Choice" bind={draft.choice} checked={true}"#,
            "unknown attribute",
        ),
    ] {
        site.reject_entry(&format!("<template><input {attrs} /></template>"), error);
    }
}

#[test]
fn radio_disabled_ack_and_checkbox_captures_are_distinct() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"<bindings>page gpu: DeviceEditor</bindings>
        <template><div>
          <for each={gpu.devices} as="device" key={device.ordinal}>
            <input type="checkbox" optional-id={device.id} label={device.label}
                   checked={device.selected}
                   on:change={gpu.device(typed(I32, device.ordinal), $event)} />
          </for>
          <input type="radio" id="mode" label="Mode" checked={gpu.selected}
                 disabled={!gpu.editable} on:press={gpu.mode(Mode.First)} />
        </div></template>"#,
    );
    required(&rust, &["GpuDevice(i32, bool)", "GpuMode(Mode)"]);
    exact(&rust, "let captured_0 = row0.ordinal;", 1);
    required(
        &rust,
        &[
            "a.id = (row0.id).as_ref()",
            "radio_input(a,",
            "Action::Ignored)",
        ],
    );
}

#[test]
fn pure_outlet_mounts_only_the_selected_native_slot() {
    let site = Site::new();
    let valid = r#"<bindings>
  prop current: FeatureId
  slot first
  slot second
</bindings>
<routes>
  <route feature={FeatureId.Predict} label="Predict" id="nav.predict" as="page"><slot name="second" /></route>
  <route feature={FeatureId.Train} label="Train" id="nav.train" as="page"><slot name="first" /></route>
</routes>
<template><outlet active={current} /></template>"#;
    let rust = site.compile_entry(valid);
    required(&rust, &["outlet: crate::view::router::Outlet<'a>"]);
    let (_, view) = rust.split_once("pub(crate) fn view").unwrap();
    assert!(view.contains("match ") && view.contains("prop_current"));
    let (predict, train) = view.split_once("FeatureId::Train =>").unwrap();
    assert!(predict.contains("let child: Element<'a, M>;"));
    assert!(predict.contains("const _PAGE: FeatureId = FeatureId::Predict;"));
    assert!(
        predict.contains(
            "child = outlet.slot_second(crate::view::router::Slot::<{ _PAGE as usize }>);"
        )
    );
    assert!(!predict.contains("slot_first("));
    assert!(train.contains("const _PAGE: FeatureId = FeatureId::Train;"));
    assert!(
        train.contains(
            "child = outlet.slot_first(crate::view::router::Slot::<{ _PAGE as usize }>);"
        )
    );
    assert!(!train.contains("slot_second("));
    assert!(train.contains("\nchild\n}"));
    assert!(!view.contains("Vec<"));
    assert_eq!(
        site.compile_entry(
            &valid.replace("slot first\n  slot second", "slot second\n  slot first")
        ),
        rust
    );
    let shared = valid
        .replace("<slot name=", r#"<div id="page"><slot name="#)
        .replace("/></route>", "/></div></route>");
    site.compile_entry(&shared);
    site.reject_entry(
        &shared.replace(
            "</template>",
            r#"<span id="page">Sibling</span></template>"#,
        ),
        "duplicate literal id 'page'",
    );
    site.reject_entry(
        &valid.replace("slot first", "slot first?"),
        "a native page slot must be required",
    );
}

#[test]
fn required_native_slots_share_the_page_action_and_preserve_explicit_widget_keys() {
    let site = Site::new();
    let rust = site.compile_entry(r#"<bindings>page owner: Draft prop recipe: OptionU64 slot progress</bindings>
<template>
  <div key={recipe}>
    <button key={owner.active} on:press={owner.compile}>Compile</button>
    <input type="checkbox" class="choice" label="Example" checked={owner.enabled} on:change={owner.enable($event)} />
    <input type="radio" id="custom" font-size={owner.size} label="Custom" checked={owner.custom} on:press={owner.select} />
    <if test={owner.active}><slot name="progress" /></if>
  </div>
</template>
<style>.choice { font-size: 12px; }</style>"#);
    required(
        &rust,
        &[
            "input_owner: &Draft, prop_recipe: Option<u64>, slot_progress: Element<'a, Action>",
            "keys.slots(layout)",
            "elements.push(flow::Item::native(slot_progress))",
        ],
    );
    exact(&rust, "keyed::single(", 2);
    required(
        &rust,
        &[
            "a.style.font_size = 12.0;",
            "a.style.font_size = input_owner.size;",
        ],
    );
}

#[test]
fn native_interaction_consumes_one_authored_child_and_a_typed_keyed_column() {
    let site = Site::new();
    site.write("theme.scss", "$bar: 34px;\n@export $bar;\n");
    let rust = site.compile_entry(
        r#"<use style="./theme.scss" />
<bindings>prop close: Interaction slot rows</bindings>
<template>
  <div>
    <div class="wrapped">
      <button class="button" interaction={close}><span>Close</span></button>
    </div>
    <div class="rows"><slot name="rows" keyed="U64" /></div>
  </div>
</template>
<style>
  .wrapped { display: flex; flex-wrap: wrap; row-gap: 8px; }
  .button { width: 64px; height: $bar; }
  .rows { height: auto; overflow-y: auto; gap: 8px; scrollbar-spacing: 4px; }
</style>"#,
    );
    required(
        &rust,
        &[
            "pub(crate) const BAR: f32 = 34.0;",
            "prop_close: impl FnOnce(iced::Length, iced::Length, Element<'a, M>) -> Element<'a, M>",
            "slot_rows: impl IntoIterator<Item = (u64, Element<'a, M>)>",
            "a.style.row_gap = Some(8.0);",
            "a.style.scrollbar_spacing = Some(4.0);",
            "a.style.height = iced::Length::Fixed(34.0);",
            "a.style.outer_width(), a.style.outer_height(), iced::widget::container(element::button_content(a.style, children)).constrain_content().padding(a.style.insets())",
        ],
    );
    exact(&rust, "let mut elements:", 1);
    required(
        &rust,
        &[
            "iced::widget::keyed_column(slot_rows).spacing(a.style.gap)",
            "element::frame(a, rows.into())",
        ],
    );
    forbidden(&rust, &["button(a,", "element::button_child("]);
    site.write(
        "theme.scss",
        "$bar: 34px; $Bar: 36px; @export $bar; @export $Bar;",
    );
    site.reject("ambiguous exported dimension");
}

#[test]
fn unsupported_native_slots_and_spacing_fail_at_the_source() {
    let site = Site::new();
    for (source, expected) in [
        (
            r#"<bindings>prop send: Interaction</bindings><template><button interaction={send} disabled={true}>Send</button></template>"#,
            "cannot consume 'disabled'",
        ),
        (
            r#"<bindings>prop send: Interaction</bindings><template><button interaction={send}><span>one</span><span>two</span></button></template>"#,
            "one authored child",
        ),
        (
            r#"<bindings>slot rows</bindings><template><div><slot name="rows" keyed="U64"/><span>footer</span></div></template>"#,
            "only child",
        ),
        (
            r#"<template><div class="a" /></template><style>.a { row-gap: -10px; }</style>"#,
            "nonnegative px",
        ),
        (
            r#"<template><div class="a" /></template><style>.a { scrollbar-spacing: 10px; }</style>"#,
            "vertical scroll",
        ),
        (
            r#"<template><div /></template><style>$a: 2px; @export $a;</style>"#,
            "component-local token",
        ),
    ] {
        site.reject_entry(source, expected);
    }
}

#[test]
fn disjunctions_restrict_only_alternatives_of_the_same_owner() {
    let site = Site::new();
    let input = r#"<bindings>
      input ui: Panel
      input other: Controls
      derive page = ui.workflow
      derive local = page == FeatureId.Train || page == FeatureId.Predict
    </bindings>
    <template>
      <div>
        <if test={local || page == FeatureId.Validate}>
          <button on:press={ui.choose}>Precision</button>
        </if>
        <if test={page == FeatureId.Live || other.workflow == FeatureId.Export}>
          <button on:press={ui.open}>Open</button>
        </if>
      </div>
    </template>"#;
    let rust = site.compile_entry(input);
    required(
        &rust,
        &[
            "matches!(feature, FeatureId::Train | FeatureId::Predict | FeatureId::Validate)",
            "!(Panel::supports(feature)) || Panel::supports_open(feature)",
        ],
    );
}

#[test]
fn separated_groups_require_two_grid_columns() {
    let site = Site::new();
    let file = r#"<template><div class="pair"><span>Left</span><span>Right</span></div></template>
      <style>.pair { display: grid; grid-template-columns: 1fr; column-rule: separator; }
      @container (min-width: 666px) { .pair { grid-template-columns: 1fr 1fr; } }</style>"#;
    assert!(
        site.compile_entry(file)
            .contains("a.style.separator = true;")
    );
    site.reject_entry(
        file.replace("1fr 1fr", "1fr 1fr 1fr").as_str(),
        "requires two grid columns",
    );
}

#[test]
fn fixed_overlay_slots_and_scroll_state_belong_to_the_mounted_surface() {
    let site = Site::new();
    site.reject_entry(r#"<template><div class="stack"><if test={true}><span>Base</span></if></div></template><style>.stack { position: relative; }</style>"#, "stack base must always be present");
    let rust = site.compile_entry(
        r#"
<bindings>prop scroll: ScrollPosition prop bounded: Bool slot default slot dialog?</bindings>
<template>
  <div class="surface">
    <div class="header">
      <if test={bounded}>
        <slot />
        <else><div class="page" remember={scroll}><slot /></div></else>
      </if>
    </div>
    <slot name="dialog" absolute={true} />
  </div>
</template>
<style>
  .surface { position: relative; background: shell; }
  .header { background: header; }
  .page { overflow-x: auto; scrollbar-width: 5px; scrollbar-spacing: 0; }
</style>"#,
    );
    required(
        &rust,
        &[
            "prop_scroll: &'a ScrollPosition",
            "a.remember = Some(",
            "a.style.scrollbar_width = Some(5.0)",
            "slot_dialog.unwrap_or_else(|| iced::widget::Space::new().width(0).height(0)",
        ],
    );
    exact(&rust, "elements.push(flow::Item::native(slot_default))", 1);
    exact(&rust, "child = flow::Item::native(slot_default);", 1);
    site.reject_entry(
        r#"<bindings>slot default</bindings><template>
      <div><if test={true}><slot /><else><slot /></else></if><slot /></div>
    </template>"#,
        "repeated slot",
    );
}

#[test]
fn borrowed_field_props_and_typed_variant_callbacks_preserve_native_access() {
    let site = Site::new();
    site.write(
        "Range.studio.html",
        r#"
<bindings>prop low: Field prop high: Field</bindings>
<template>
  <input type="number" id={fieldId(low)} bind={low} max={high.value} />
  <input type="number" id={fieldId(high)} bind={high} min={low.value} />
</template>"#,
    );
    let rust = site.compile_entry(
        r#"
<use component="Range" from="./Range.studio.html" />
<bindings>
  input settings: TrainDraft
  page train: TrainPage
  derive low = settings.group.min_strength
  derive rate = settings.recipe.lr
  derive limit = fieldConstraint(rate)
</bindings>
<template>
  <div>
    <Range low={low} high={settings.group.max_strength} />
    <input type="number" value-type="F64" value={train.effective} constraint={limit}
      on:change={train.recipe(Edit.Lr($event))} />
    <button on:press={train.recipe(Edit.Kind(train.current))}>Change</button>
  </div>
</template>"#,
    );
    exact(&rust, "input_settings.bind(", 3);
    required(
        &rust,
        &[
            "field_group::field_min_strength::FIELD",
            "field_group::field_max_strength::FIELD",
            "field_recipe::field_lr::FIELD",
            ").constraint;",
            "TrainRecipe(Edit)",
            "matches!(v, Edit::Kind(_))",
            "Edit::Lr({ let value: f64 = event; value })",
            "Edit(EditCadence, Result<",
        ],
    );
    forbidden(&rust, &["trait Controller", "fn update("]);
}

#[test]
fn only_stateless_page_owners_receive_bound_actions_directly() {
    let site = Site::new();
    let field = r#"<input type="number" bind={settings.epochs} />"#;
    let editor = site.compile_entry(&format!(
        "<bindings>input settings: Draft</bindings><template>{field}</template>"
    ));
    assert!(editor.contains("pub(crate) trait Controller"));
    assert!(editor.contains("owner.edit(arg0, vec![arg1?])?;"));
    let page = site.compile_entry(&format!(
        r#"
<bindings>page form: Owner input settings: Draft state open: Bool = false</bindings>
<template><div>
    <button on:press={{toggle()}}>Options</button>
    <if test={{open}}>{field}</if>
</div></template>
<controller>action toggle() {{ open = !open }}</controller>"#
    ));
    assert!(page.contains("pub(crate) trait Controller"));
    assert!(page.contains("if !((next.open))"));
    assert!(page.contains("owner.edit(arg0, vec![arg1?])?;"));
}

#[test]
fn checked_integer_conversion_and_dynamic_field_ownership_are_explicit() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"
<bindings>global snapshot: Snapshot</bindings>
<template>
  <span>{checked(I32, snapshot.count) ?? 0}</span>
  <span>{checked(U32, 18446744073709551615) ?? 0}</span>
</template>"#,
    );
    required(
        &rust,
        &[
            "i32::try_from(input_snapshot.count).ok()",
            "u32::try_from(18446744073709551615u64).ok()",
        ],
    );
    for (expr, problem) in [
        ("checked(F32, 1)", "integer target"),
        ("checked(I32, 1.5)", "integer input"),
        ("checked(U64, false)", "expected Number"),
    ] {
        site.reject_entry(
            &format!("<template><span>{{{expr}}}</span></template>"),
            problem,
        );
    }
}

#[test]
fn ordinary_child_state_retires_on_parent_dismissal() {
    let site = Site::new();
    site.write("App.studio.html", r#"
<use component="Panel" from="./Panel.studio.html" />
<bindings>state retained visible: Bool = true</bindings>
<template><div><button on:press={close()}>Close</button><if test={visible}><Panel /></if></div></template>
<controller>action close() { visible = false }</controller>"#);
    site.write(
        "Panel.studio.html",
        r#"
<bindings>state draft: Text = "" state retained history: Bool = true</bindings>
<template><button selected={history} on:press={edit()}>{draft}</button></template>
<controller>action edit() { draft = "draft" }</controller>"#,
    );
    let rust = site.compile();
    let (_, update) = rust.split_once("fn update(").unwrap();
    assert!(update.contains("if !((next.visible)) { next.draft ="));
    assert!(!update.contains("next.history ="));
}

#[test]
fn percentages_read_the_nearest_definite_parent_after_its_padding() {
    let site = Site::new();
    site.write("theme.scss", "$split: 37.5%; @export $split;");
    let rust = site.compile_entry(
        r#"
<use style="./theme.scss" />
<bindings>prop extent: F32</bindings>
<template><div class="surface" width={extent}>
  <div class="pane"><span class="caption">Caption</span></div>
</div></template>
<style>
  .surface { height: 120px; padding: 2px 4px; }
  .pane { width: $split; height: 50%; padding: 10px; }
  .caption { width: 25%; height: 100%; }
</style>"#,
    );
    required(&rust, &["pub(crate) const SPLIT: f32 = 0.375;"]);
    exact(
        &rust,
        "let inner_width = if a.style.border_box { (extent - a.style.insets().x())",
        2,
    );
    required(
        &rust,
        &[
            "let inner_height = if a.style.border_box { (extent - a.style.insets().y())",
            "a.style.width_fraction = 0.375;",
            "a.style.height_fraction = 0.5;",
            "iced::Length::Fixed(inner_width * 0.375)",
            "iced::Length::Fixed(inner_height * 0.5)",
            "iced::Length::Fixed(inner_width * 0.25)",
            "a.style.height = iced::Length::Fill;",
        ],
    );
    let site = Site::new();
    for (parent, child, problem) in [
        ("width: auto", "width: 10%", "definite parent width"),
        ("height: auto", "height: 0%", "definite parent height"),
        ("width: 20px", "height: 90%", "definite parent height"),
        (
            "height: 20px; overflow-y: auto",
            "height: 10%",
            "definite parent height",
        ),
        (
            "width: 20px; display: grid",
            "width: 25%",
            "definite parent width",
        ),
        ("width: 20px", "width: 105%", "unsupported width"),
        ("height: 80px", "height: -10%", "unsupported height"),
    ] {
        site.reject_entry(
            &format!(
                r#"
<template><div class="a"><div class="b" /></div></template>
<style>.a {{ {parent}; }} .b {{ {child}; }}</style>"#
            ),
            problem,
        );
    }
}

#[test]
fn mapped_slot_text_focus_and_icon_labels_share_direct_page_actions() {
    let site = Site::new();
    let document = r#"
<bindings>page panel: Inspector slot tool</bindings>
<template><div class="host" class:covered={panel.busy}>
  <input type="text" value={panel.value} on:focus={panel.focus} on:change={panel.change($event)} />
  <button title={panel.caption} on:press={panel.activate(typed(U16, panel.index), typed(Choice, panel.choice))}>
    <img src={panel.icon} alt={panel.caption} />
  </button>
  <slot name="tool" message="ToolAction" on:message={panel.tool($event)} />
</div></template>
<style>.host { background: workspace; } .covered { visibility: hidden; }</style>"#;
    let rust = site.compile_entry(document);
    for code in [
        "slot_tool: Element<'a, ToolAction>",
        "slot_tool.map(Action::PanelTool)",
        "PanelTool(ToolAction),",
        "PanelActivate(u16, Choice),",
        "<Choice as Clone>::clone(&(input_panel.choice))",
        "input_panel.focus.then_some(Action::PanelFocus)",
        "accessible_name: Some((input_panel.caption).to_string())",
        "a.style.hidden = true;",
        "a.style.paint.background = Paint::Workspace;",
    ] {
        assert!(rust.contains(code), "missing {code}");
    }
    forbidden(&rust, &["trait Controller"]);
    let optional = site.compile_entry(&document.replace("slot tool", "slot tool?"));
    assert!(optional.contains("slot_tool: Option<Element<'a, ToolAction>>"));
    assert!(
        optional.contains("elements.extend(slot_tool.map(|child| child.map(Action::PanelTool)).map(flow::Item::native))")
    );
    assert!(optional.contains("if slot_tool.is_some() {"));
    assert!(optional.contains("keys.slots(layout)"));
    site.reject_entry(
        &document.replace(
            "message=\"ToolAction\"",
            "message=\"ToolAction\" keyed=\"U64\"",
        ),
        "ordinary native slot",
    );
    site.reject_entry(
        &document.replace("message=\"ToolAction\"", ""),
        "requires 'message'",
    );
    assert!(
        !site
            .compile_entry(&document.replace("alt={panel.caption}", "alt=\"\""))
            .contains("accessible_name: Some(")
    );
}

#[test]
fn selects_borrow_or_own_typed_options_and_forward_the_selected_value() {
    let site = Site::new();
    let source = r#"
<bindings>page panel: Inspector prop entries: [Choice]</bindings>
<template><div>
  <select items={entries} as="entry" selected={panel.chosen} label={entry.name}
          wheel={false} placeholder="Pick" id="picker" option-id={id("choice", entry.id)}
          disabled={!panel.active} on:change={panel.pick($event)} class="picker" />
  <input type="text" value={panel.name} class="editor" on:change={panel.name($event)} />
</div></template>
<style>.picker { width: 90px; } .picker, .editor { padding: 4px; }</style>"#;
    let rust = site.compile_entry(source);
    for part in [
        "impl std::borrow::Borrow<[Choice]> + 'a",
        "iced::widget::pick_list((input_panel.chosen).clone()",
        "|item: &Choice| (item.name).to_string()",
        "wheel_selection(false)",
        "option_id(|item|",
        "select(a, list, Action::PanelPick)",
        "PanelPick(Choice),",
    ] {
        assert!(rust.contains(part), "missing {part}");
    }
    site.reject_entry(
        &source.replace("[Choice]", "Choice"),
        "select requires a list prop",
    );
    site.reject_entry(&source.replace(" as=\"entry\"", ""), "requires 'as'");
}

#[test]
fn optional_actions_follow_the_typed_parent_through_pure_components() {
    let site = Site::new();
    site.write(
        "Trigger.studio.html",
        r#"
<bindings>prop invoke: Action? slot default</bindings>
<template><button on:press={invoke}><slot /></button></template>"#,
    );
    let source = r#"<use component="Trigger" from="./Trigger.studio.html" />
<bindings>prop close: Action?</bindings>
<template><Trigger invoke={close}><span>Close</span></Trigger></template>"#;
    let rust = site.compile_entry(source);
    required(
        &rust,
        &["prop_close: Option<M>", "a.press = prop_close.clone();"],
    );
    forbidden(&rust, &["enum Action"]);
    site.reject_entry(
        &source.replace("prop close:", "global owner: Shell prop close:"),
        "Action? parameters require a pure layout",
    );
}

#[test]
fn retained_groups_require_scoped_dismissal_and_preserve_optional_action_permission() {
    let site = Site::new();
    let source = r#"<bindings>prop close: Action? prop open: Bool</bindings>
    <template>
      <div return-focus="trigger" on:escape={close}>
        <div hidden={!open}><button on:press={close}><img src={Icon.Settings} alt="" disabled={close == none} />Close</button></div>
        <div suspend={open}><button id="trigger" on:press={close}>Trigger</button></div>
      </div>
    </template>"#;
    let rust = site.compile_entry(source);
    for binding in [
        "a.return_focus = Some(",
        "a.escape = prop_close.clone();",
        "Cover::Hidden",
        "Cover::Suspend",
        "a.disabled = (prop_close).is_none();",
    ] {
        assert!(rust.contains(binding), "missing {binding}");
    }
    site.reject_entry(
        &source.replace("on:escape={close}", ""),
        "requires 'on:escape'",
    );
    site.reject_entry(
        &source.replace("suspend={open}", "suspend={open} inert={open}"),
        "choose one of inert, suspend or hidden",
    );
}

#[test]
fn details_keep_a_fixed_child_index_during_grid_reflow() {
    let site = Site::new();
    let source = r#"
<bindings>page panel: Panel</bindings>
<template>
  <div class="grid" detail-after={panel.index}>
    <div><input type="number" value-type="U32" value={panel.max} min={0} max={panel.limit}
        ignore-scroll={true} on:change={panel.maximum($event)} /></div>
    <for each={panel.rows} as="row" key={row.id}>
      <div class="header" title={row.caption} title-for={row.id}>
        <input class="check" type="checkbox" label={row.name} checked={row.active} on:change={panel.active($event)} />
        <span class="amount">{row.value}</span>
      </div>
    </for>
  </div>
</template>
<style>
 .grid { display: grid; grid-template-columns: 1fr 1fr; }
 .header { align-items: end; background: workspace-header; }
 .check { box-size: 13px; gap: 3px; }
 .amount { text-align: right; }
</style>"#;
    let rust = site.compile_entry(source);
    for part in [
        "a.style.detail_after = Some(input_panel.index)",
        "a.style.box_size = Some(13.0)",
        "a.style.gap = 3.0",
        "a.style.align_end = true",
        "a.style.text_end = true",
        "a.style.paint.background = Paint::WorkspaceHeader",
        "PanelMaximum(u32),",
        "keys.fixed(",
        "keys.push(",
        "keys.mount(layout)",
    ] {
        assert!(rust.contains(part), "missing {part}");
    }
    site.reject_entry(
        &source
            .replace("<div><input", "<if test={true}><input")
            .replace(" /></div>", " /></if>"),
        "fixed first div",
    );
}

#[test]
fn pure_layouts_borrow_native_leaf_vectors_without_an_extra_list() {
    let site = Site::new();
    let source = r#"
<bindings>prop count: Usize prop spacing: F32 slot charts slot groups</bindings>
<template>
  <div>
    <div class="plots" columns={count} gap={spacing}><slot name="charts" many={true} /></div>
    <div class="row"><slot name="groups" many={true} /></div>
  </div>
</template>
<style>
  .plots { display: grid; height: 100%; }
  .row { display: flex; flex-wrap: wrap; }
</style>"#;
    let rust = site.compile_entry(source);
    for part in [
        "prop_count: usize",
        "slot_charts: Vec<Element<'a, M>>",
        "let v0 = prop_count;",
        "let v1 = prop_spacing;",
        "a.style.columns = usize::max(v0, 1);",
        "a.style.gap = v1;",
        "div(a, slot_charts.into_iter().map(flow::Item::native).collect())",
        "div(a, slot_groups.into_iter().map(flow::Item::native).collect())",
    ] {
        assert!(rust.contains(part), "missing {part}");
    }
    forbidden(&rust, &["keyed::Keys"]);
    for (old, replacement, reason) in [
        ("slot charts", "slot charts?", "ordinary required slot"),
        ("many={true}", "many={false}", "ordinary required slot"),
        (
            "many={true}",
            "many={true} keyed=\"U64\"",
            "ordinary required slot",
        ),
        ("slot charts", "global app: App slot charts", "pure mounted"),
        (
            "<slot name=\"charts\"",
            "<span>before</span><slot name=\"charts\"",
            "only child",
        ),
        (
            "display: grid;",
            "display: flex;",
            "columns requires display: grid",
        ),
        (
            "display: grid;",
            "display: grid; grid-template-columns: 1fr;",
            "also supplied by CSS",
        ),
    ] {
        site.reject_entry(&source.replace(old, replacement), reason);
    }
}

#[test]
fn passive_tooltips_keep_authored_text_metrics_and_borrowed_status_strings() {
    let site = Site::new();
    let app = r#"
<bindings>prop timing: Window</bindings>
<template>
  <div>
    <div class="line" title-for="Frame" title={match timing.status {
      State.Missing => timing.detail, State.Ready => "Ready"
    }}><span>Frame</span></div>
    <span class="status" title={match timing.status {
      State.Missing => timing.detail, State.Ready => "Rate " + timing.rate
    }}>Rate</span>
  </div>
</template>
<style>
  .line { tooltip-font-size: 12px; tooltip-max-width: 290px; tooltip-overflow-wrap: normal; }
  .status { tooltip-width: 280px; tooltip-overflow-wrap: anywhere; }
</style>"#;
    let rust = site.compile_entry(app);
    for part in [
        "a.style.tooltip.max_width = 290.0;",
        "a.style.tooltip.width = 280.0;",
        "a.style.tooltip.wrap_anywhere = true;",
        "a.style.tooltip.wrap_anywhere = false;",
        "a.style.tooltip.font_size = 12.0;",
        "let v0 = prop_timing;",
        "State::Missing => AsRef::<str>::as_ref(&(v0.detail))",
        "State::Missing => (v0.detail).to_string()",
        "a.title.take().map(|title| (title, a.style.tooltip))",
    ] {
        assert!(rust.contains(part), "missing {part}");
    }
    site.reject_entry(
        &app.replace("tooltip-width: 280px", "tooltip-width: 80%"),
        "length",
    );
    site.reject_entry(
        &app.replace("anywhere", "sometimes"),
        "unsupported tooltip-overflow-wrap",
    );
    site.reject_entry(
        &app.replace("<span>Frame", "<span class=\"line\">Frame"),
        "incompatible property",
    );
}

#[test]
fn only_native_slots_inside_a_retained_list_require_owned_elements() {
    let site = Site::new();
    site.write(
        "Frame.studio.html",
        r#"
<bindings>slot default</bindings>
<template><div><slot /></div></template>"#,
    );
    let document = r#"
<use component="Frame" from="./Frame.studio.html" />
<bindings>page panel: Tools slot before slot editor? slot tail slot below</bindings>
<template>
  <div>
    <slot name="before" message="Leaf" on:message={panel.child($event)} />
    <div class="rows" detail-after={panel.index}>
      <div>
        <if test={panel.open}>
          <Frame><slot name="editor" message="Leaf" on:message={panel.child($event)} /></Frame>
        </if>
      </div>
      <for each={panel.rows} as="row" key={row.id}><span>{row.name}</span></for>
      <slot name="tail" />
    </div>
    <div><slot name="below" /></div>
  </div>
</template>
<style>.rows { display: grid; }</style>"#;
    let rust = site.compile_entry(document);
    for part in [
        "slot_before: Element<'a, Leaf>",
        "slot_editor: Option<Element<'static, Leaf>>",
        "slot_tail: Element<'static, Action>",
        "slot_below: Element<'a, Action>",
        "slot_editor.map(|child| child.map(Action::PanelChild))",
        "keys.mount(layout)",
    ] {
        assert!(rust.contains(part), "missing {part}");
    }
    let ordinary = document.replace(
        "<for each={panel.rows} as=\"row\" key={row.id}><span>{row.name}</span></for>",
        "<span>{panel.name}</span>",
    );
    let rust = site.compile_entry(&ordinary);
    required(
        &rust,
        &[
            "slot_editor: Option<Element<'a, Leaf>>",
            "slot_tail: Element<'a, Action>",
        ],
    );
    forbidden(&rust, &["keys.mount(layout)"]);
}

#[test]
fn readonly_text_takes_no_edit_or_focus_callback() {
    let site = Site::new();
    let app = r#"
<bindings>prop display: Text</bindings>
<template><input type="text" id="value" value={display} readonly={true} width={112} /></template>"#;
    let rust = site.compile_entry(app);
    required(&rust, &["readonly_text(a, AsRef::<str>::as_ref(&(v0)))"]);
    forbidden(&rust, &["enum Action"]);
    for attr in [
        "on:change={owner.edit($event)}",
        "on:focus={owner.focus}",
        "on:submit={owner.save}",
        "placeholder=\"hint\"",
        "disabled={true}",
    ] {
        site.reject_entry(
            &app.replace("width={112}", attr),
            "without editing attributes",
        );
    }
    site.reject_entry(
        &app.replace("readonly={true}", "readonly={false}"),
        "readonly={true}",
    );
    site.reject_entry(
        &app.replace("value={display}", "bind={display}"),
        "unknown attribute 'readonly'",
    );
}

#[test]
fn a_conditional_child_keeps_the_same_formatting_context_and_branch_key_at_any_arity() {
    let site = Site::new();
    site.write(
        "Layer.studio.html",
        r#"<bindings>slot default</bindings>
        <template><div id="layer"><slot /></div></template>"#,
    );
    site.write(
        "Panel.studio.html",
        r#"<use component="Layer" from="./Layer.studio.html" />
        <bindings>slot default</bindings>
        <template><Layer><slot /></Layer></template>"#,
    );
    let source = r#"
<use component="Panel" from="./Panel.studio.html" />
<bindings>prop open: Bool</bindings>
<template>
  <Panel>
    <if test={open}>
      <span>Expanded</span>
      <else><span>Closed</span></else>
    </if>
  </Panel>
</template>"#;
    let rust = site.compile_entry(source);
    required(
        &rust,
        &["div_with(a, children, |layout| keys.slots(layout))"],
    );
    exact(&rust, "keys.fixed(", 2);
    for replacement in ["", "<else><span>Closed</span><span>Details</span></else>"] {
        let rust =
            site.compile_entry(&source.replace("<else><span>Closed</span></else>", replacement));
        required(
            &rust,
            &["div_with(a, children, |layout| keys.slots(layout))"],
        );
        forbidden(&rust, &["keys.only("]);
    }
}

#[test]
fn one_child_per_arm_uses_direct_assignments_after_component_expansion() {
    let site = Site::new();
    site.write(
        "App.studio.html",
        r#"<use component="Content" from="./Content.studio.html" />
<bindings>prop open: Bool</bindings>
<template><div><button>
  <match value={open}>
    <case value={true}><Content /></case>
    <case value={false}><span>Closed</span></case>
  </match>
</button></div></template>"#,
    );
    let content = "Content.studio.html";
    site.write(content, "<template><span>Opened</span></template>");
    let rust = site.compile();
    forbidden(&rust, &["Vec<"]);
    exact(&rust, "child = flow::Item::text(", 2);
    required(
        &rust,
        &[
            r#"= ("Opened").into();"#,
            "child = flow::Item::new(a.style, button(a, children));",
            "child = div(a, children);",
        ],
    );
    let line = rust.lines().position(|s| s.contains("Opened")).unwrap() + 1;
    assert!(site.output("studio.map.json").contains(&format!(
        r#"{{"generated":{line},"kind":"element","source":{{"file":"{content}""#
    )));

    site.write(content, "<template><span>A</span><span>B</span></template>");
    let rust = site.compile();
    exact(&rust, "elements.push(flow::Item::text(", 3);
    required(
        &rust,
        &["child = flow::Item::new(a.style, button(a, children));"],
    );
    forbidden(&rust, &["element::button_child("]);
}

#[test]
fn inline_captions_format_once_and_keep_line_separators_without_extra_children() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"
<bindings>prop label: Text prop sequence: U32</bindings>
<template>
  <div>
    <button>{label} {sequence}</button>
    <button>Entry {sequence}</button>
    <span>{label}  {sequence}</span>
    <button>
      <span>{label}</span>
      <span>{sequence}</span>
    </button>
  </div>
</template>"#,
    );
    exact(&rust, "elements.push(flow::Item::text(", 3);
    exact(&rust, "child = flow::Item::text(", 2);
    required(
        &rust,
        &[
            "span(a, content)).preceded_by_space()",
            r#"= ((v0).to_string()).into();"#,
            r#"format!("{}{}{}", v0, " ", v1).into()"#,
            r#"format!("{}{}", "Entry ", v1)"#,
            r#"format!("{}{}{}", v0, "  ", v1)"#,
        ],
    );
}

#[test]
fn label_and_target_use_the_same_lexical_row_in_both_orders() {
    let site = Site::new();
    let label = r#"<label for={id("dev", device.ordinal)}>Active</label>"#;
    let field = r#"<input type="checkbox" id={id("dev", device.ordinal)} label="Device"
        checked={device.selected} on:change={gpu.device(typed(I32, device.ordinal), $event)} />"#;
    for row in [format!("{label}{field}"), format!("{field}{label}")] {
        let rust = site.compile_entry(&format!(
            r#"
<bindings>page gpu: DeviceEditor</bindings>
<template><div>
  <for each={{gpu.devices}} as="device" key={{device.ordinal}}>{row}</for>
</div></template>"#
        ));
        let associations: Vec<_> = rust
            .lines()
            .filter(|line| line.contains("module_path!()"))
            .collect();
        assert_eq!(associations.len(), 2, "{associations:?}");
        assert!(
            associations
                .iter()
                .all(|line| line.contains("(row0.ordinal).to_owned()"))
        );
    }
}

#[test]
fn formatting_contexts_resolve_shorthands_in_source_order() {
    let site = Site::new();
    let source = r#"
<template>
  <div class="row">
    <div class="child"><span>One</span> <span>two</span></div>
    <div class="tiles"><div></div><div></div></div>
  </div>
</template>
<style>
.row { display: flex; align-items: baseline; flex-wrap: wrap; gap: 2px 6px; row-gap: 7px; }
.child { flex: 2 1 44px; flex-shrink: 3; min-width: 0; padding: 1px 3px 5px; padding-left: 7px; }
.tiles { display: grid; grid-template-columns: repeat(auto-fill, minmax(90px, 1fr)); grid-auto-rows: minmax(0, 1fr); }
</style>"#;
    let rust = site.compile_entry(source);
    for assignment in [
        "baseline = true",
        "wrap = true",
        "column_gap = Some(6.0)",
        "row_gap = Some(7.0)",
        "grow = 2.0",
        "shrink = 3.0",
        "basis = iced::Length::Fixed(44.0)",
        "padding[2] = 5.0",
        "padding[3] = 7.0",
        "min_width = 0.0",
        "auto_fill = 90.0",
        "equal_rows = Some(true)",
        "Style::initial(Tag::Text",
    ] {
        assert!(rust.contains(assignment), "missing {assignment}");
    }
    let reset = site.compile_entry(&source.replace(
        "gap: 2px 6px; row-gap: 7px;",
        "row-gap: 7px; column-gap: 11px; gap: 3px 3px; justify-content: space-between;",
    ));
    for assignment in [
        "gap = 3.0",
        "row_gap = None",
        "column_gap = None",
        "space_between = true",
    ] {
        assert!(reset.contains(assignment), "missing {assignment}");
    }
    for (valid, invalid, reason) in [
        (
            "minmax(90px, 1fr)",
            "minmax(0px, 1fr)",
            "unsupported grid-template-columns",
        ),
        (
            "minmax(90px, 1fr)",
            "minmax(90px, 2fr)",
            "unsupported grid-template-columns",
        ),
        ("2 1 44px", "2 -1 44px", "unsupported flex"),
        ("2px 6px", "2px 6px 8px", "unsupported gap"),
        (
            "minmax(0, 1fr)",
            "minmax(3px, 2fr)",
            "unsupported grid-auto-rows",
        ),
    ] {
        site.reject_entry(&source.replace(valid, invalid), reason);
    }
}

#[test]
fn substitution_separators_survive_branch_and_slot_expansion() {
    let site = Site::new();
    site.write(
        "Parts.studio.html",
        r#"<bindings>slot default</bindings><template><slot /></template>"#,
    );
    let rust = site.compile_entry(r#"<use component="Parts" from="Parts.studio.html"/>
<bindings>prop show: Bool prop epoch: U32 prop count: U32</bindings>
<template><div><if test={show}>{"Epoch"} {epoch}</if><Parts>{"/"} {count}</Parts><button>Go</button></div></template>"#);
    exact(&rust, r#"= (" ").into();"#, 2);
}

#[test]
fn overflow_and_grid_shorthands_replace_their_earlier_values() {
    let site = Site::new();
    let rust = site.compile_entry(
        r#"
<template><div class="frame">
 <div class="first" />
 <div class="second" />
</div></template>
<style>
 .frame {display:grid;}
 @container (min-width: 240px) { .frame {grid-template-columns: 1fr 1fr;} }
 .frame {grid-template-columns: 1fr;}
 .first {overflow-x:auto;overflow:clip;overflow-y:hidden;}
 .second {overflow:hidden;overflow-y:auto;}
</style>"#,
    );
    forbidden(&rust, &["a.style.breakpoint = 240.0;"]);
    required(
        &rust,
        &[
            "a.style.overflow_x = taffy::Overflow::Clip;",
            "a.style.overflow_y = taffy::Overflow::Hidden;",
            "a.style.overflow_x = taffy::Overflow::Hidden;",
            "a.style.overflow_y = taffy::Overflow::Scroll;",
        ],
    );
    forbidden(&rust, &["a.style.overflow_x = taffy::Overflow::Scroll;"]);
    site.reject_entry(
        r#"<template><div class="a" /></template>
<style>.a {overflow-x:auto;overflow:hidden;scrollbar-width:6px;}</style>"#,
        "scrollbar styling",
    );
}

#[test]
fn native_interaction_buttons_reject_unavailable_states_on_shared_properties() {
    let site = Site::new();
    for state in [
        "selected",
        "disabled",
        "busy",
        "invalid",
        "selected:busy:busy:invalid",
    ] {
        site.reject_entry(
            &format!(
                r#"<bindings>prop click: Interaction</bindings>
<template><button class="probe" interaction={{click}}><span>Run</span></button></template>
<style>.probe:{state} {{ margin-top: 1px; }}</style>"#
            ),
            "incompatible property 'margin-top'",
        );
    }
}

#[test]
fn prepared_site_launches_only_validated_literal_changes() {
    use std::os::unix::net::UnixListener;
    let site = Site::new();
    let source = r#"<use style="./controls.scss" />
<use component="Field" from="./Field.studio.html" />
<template><div class="group"><Field label="Epochs">Read only</Field><Field label={("Fixed")}>Pinned</Field><button id="browse">Browse</button></div></template>"#;
    site.write("App.studio.html", source);
    site.write("Field.studio.html",r#"<bindings>prop label: Text slot default</bindings><template><div><span class="group__caption">{label}</span><slot /></div></template>"#);
    let rules = r#"@use "./tokens.scss";
.group { gap: $space; &__caption { font-size: 12px; color: $ink; } }"#;
    site.write("controls.scss", rules);
    let tokens = "$space: 4px; @theme light { $ink: #445566; } @theme dark { $ink: #ddeeff; }";
    site.write("tokens.scss", tokens);
    let out = site.0.join("out");
    let launch = site.prepare();
    let cap = fs::read(out.join("studio.cap")).unwrap();
    let root = site.0.join("site");
    let values = || {
        let result = launch(&root);
        assert!(result.status.success(), "{}", errors(result));
        let hex = String::from_utf8(result.stdout).unwrap();
        assert!(
            hex.trim()
                .bytes()
                .all(|c| c.is_ascii_digit() || (b'a'..=b'f').contains(&c))
        );
        hex
    };
    let rejects = |reason: &str| {
        let result = launch(&root);
        assert!(!result.status.success() && result.stdout.is_empty());
        let message = errors(result);
        assert!(message.contains(reason), "{message}");
    };
    let baseline = values();
    site.write(
        "tokens.scss",
        &tokens.replace("4px", "7px").replace("#ddeeff", "#002277"),
    );
    let themed = values();
    assert_ne!(themed, baseline);
    site.write("controls.scss", &rules.replace("12px", "14px"));
    let nested = values();
    assert_ne!(nested, themed);
    site.write(
        "App.studio.html",
        &source
            .replace("Epochs", "Passes")
            .replace("Read only", "Labels")
            .replace("Browse", "Open"),
    );
    let edited = values();
    assert_ne!(edited, nested);
    assert!(edited.contains("506173736573") && edited.contains("4f70656e"));
    assert_eq!(fs::read(out.join("studio.cap")).unwrap(), cap);
    site.write("tokens.scss", tokens);
    site.write("controls.scss", rules);
    site.write("App.studio.html", source);
    assert_eq!(values(), baseline);
    for (old, new) in [
        ("browse", "other"),
        ("Fixed", "Changed"),
        ("Browse", "{unknown}"),
        ("Browse", "<span>Browse</span>"),
    ] {
        site.write("App.studio.html", &source.replace(old, new));
        rejects("App.studio.html:3:");
    }
    site.write(
        "App.studio.html",
        &source.replace("Browse", &"x".repeat(32768)),
    );
    rejects("authoring data exceeds");
    site.write("App.studio.html", source);
    site.write("controls.scss", &rules.replace("12px", "0px"));
    rejects("controls.scss:2:");
    site.write(
        "controls.scss",
        &rules.replace("./tokens.scss", "../../tokens.scss"),
    );
    rejects("import escapes");
    site.write("controls.scss", rules);
    let linked = root.join("extra.scss");
    symlink(root.join("tokens.scss"), &linked).unwrap();
    rejects("only regular files");
    fs::remove_file(&linked).unwrap();
    let _socket = UnixListener::bind(&linked).unwrap();
    rejects("only regular files");
    fs::remove_file(&linked).unwrap();
    let alias = site.0.join("alias");
    symlink(&root, &alias).unwrap();
    assert!(!launch(&alias).status.success());
    assert_eq!(values(), baseline);
    fs::write(out.join("studio.cap"), &cap[..cap.len() - 1]).unwrap();
    rejects("incompatible installed site");
    site.compile();
    site.absent("studio.cap");
}

#[test]
fn installed_input_styles_keep_the_bound_number_and_passive_text_distinct() {
    let site = Site::new();
    site.write(
        "App.studio.html",
        r#"<bindings>input draft: TrainDraft</bindings>
<template><div layout="pair"><div slot="body">
  <input class="limit" type="number" bind={draft.settings.minimum} cadence="debounced" />
  <input class="caption" type="text" readonly={true} value="Summary" />
</div></div></template>
<style>.caption, .limit { width: 72px; }</style>"#,
    );
    site.write(
        "layouts/index.studio.html",
        r#"<layout key="wide" label="Wide" templates="pair.studio.html" styles="common.scss" />"#,
    );
    site.write(
        "layouts/pair.studio.html",
        r#"<template name="pair"><div><slot name="body"/></div></template>"#,
    );
    let styles = "layouts/common.scss";
    site.write(styles, ".limit { width: 64px; } .caption { padding: 4px; }");
    let launch = site.prepare();
    let rust = site.output("studio.rs");
    required(
        &rust,
        &[
            "input: Some(reader::InputKind::Number)",
            "input: Some(reader::InputKind::Text)",
            "EditCadence::Debounced",
            "readonly_text(a,",
        ],
    );
    site.write(styles, ".limit { padding: 4px; }");
    let result = launch(&site.0.join("site"));
    assert!(!result.status.success());
    assert!(errors(result).contains("incompatible property 'padding'"));
}

#[test]
fn layouts_place_live_slots_and_change_designs_without_replacing_bindings() {
    let site = Site::new();
    let root = site.0.join("site");
    let app = r#"<bindings>prop action: Action? prop label: Text</bindings>
<template><div layout="pair">
  <div slot="action"><button class="action" selected={true} on:press={action}>{label}</button></div>
  <div slot="summary"><span id="notice">Active</span></div>
</div></template>
<style>.action { appearance: studio; }</style>"#;
    let index =
        r#"<layout key="wide" label="Wide" templates="pair.studio.html" styles="common.scss" />"#;
    let html = r#"<template name="pair"><div class="bar"><slot name="action"/><slot name="summary"/></div></template>"#;
    let css = r#"$gap: 5px; @export $gap;
@theme light { $ink: #112233; }
@theme dark { $ink: #abcdef; }
@export $ink;
.bar { display:flex; gap:$gap; }
.action:selected { color:$ink; }
.action:hover { background: primary; }"#;
    let path = "layouts/pair.studio.html";
    let styles = "layouts/common.scss";
    let entry = "layouts/index.studio.html";
    site.write("App.studio.html", app);
    site.write(entry, index);
    site.write(path, html);
    site.write(styles, css);
    let launch = site.prepare();
    let installed = site.output("studio.rs");
    let cap = fs::read(site.0.join("out/studio.cap")).unwrap();
    assert!(installed.contains("tag: \"button\", input: None"));
    exact(&installed, "layout::compose(", 1);
    exact(&installed, "layout::apply(", 1);
    let manifest = site.output("studio.inputs.json");
    for file in [entry, path, styles] {
        assert!(manifest.contains(file));
    }
    let packet = || {
        let response = launch(&root);
        assert!(response.status.success(), "{}", errors(response));
        response.stdout
    };
    let reject = |reason: &str| {
        let response = launch(&root);
        assert!(!response.status.success() && response.stdout.is_empty());
        let message = errors(response);
        assert!(message.contains(reason), "{message}");
    };
    let ordinary = packet();
    site.write(
        styles,
        &css.replace("color:$ink", "color:$alias")
            .replace("@export $ink;", "@export $ink; $alias: $ink;"),
    );
    let _ = packet();
    site.write(
        path,
        &html.replace(
            r#"<slot name="action"/>"#,
            r#"<div class="child"><slot name="action"/></div>"#,
        ),
    );
    for width in ["0%", "25.5%", "100%", "fill", "1fr"] {
        let scrolling = format!(
            "{css} .bar {{ overflow: auto; overflow-x: auto; }} .child {{ width: {width}; }}"
        );
        site.write(styles, &scrolling);
        reject("cannot fill unbounded scrolling content");
        site.write(
            styles,
            &format!("{scrolling} .child {{ max-width: 50px; }}"),
        );
        let _ = packet();
        site.write(styles, &format!("{scrolling} .bar {{ overflow: auto; }}"));
        let _ = packet();
    }
    site.write(path, html);
    let compound = css.replace(
        ".action:hover",
        ".action:hover:hover, .action:selected:focus-visible:active",
    );
    site.write(styles, &compound);
    assert_ne!(packet(), ordinary);
    site.write(
        styles,
        &css.replace("5px", "10px").replace("#abcdef", "#ffeedd"),
    );
    let themed = packet();
    assert_ne!(ordinary, themed);
    site.write(path,r#"<template name="pair"><div class="bar"><h2>Overview</h2><div><slot name="summary"/></div><slot name="action"/></div></template>"#);
    let reordered = packet();
    assert_ne!(themed, reordered);
    let extension = r#"<layout key="custom" label="Custom" templates="pair.studio.html" styles="common.scss narrow.scss" />"#;
    let alternate = format!("{extension}\n{index}");
    site.write(entry, &alternate);
    site.write(
        "layouts/narrow.scss",
        ".bar { display: grid; grid-template-columns: 1fr 1fr; overflow: clip; }",
    );
    assert_ne!(packet(), reordered);
    assert_eq!(installed, site.output("studio.rs"));
    assert_eq!(cap, fs::read(site.0.join("out/studio.cap")).unwrap());

    site.write(entry, &alternate.replace("custom", "wide"));
    reject("duplicate or invalid layout name");
    site.write(entry, &alternate.replace("narrow.scss", "../theme.scss"));
    reject("unsafe styles file");
    site.write(entry, &alternate);
    for (original, replacement, reason) in [
        (r#"<slot name="action"/>"#, "", "missing slot"),
        ("summary", "action", "duplicate slot"),
        ("summary", "other", "unknown slot"),
        (
            r#"class="bar""#,
            r#"id="notice""#,
            "unknown layout attribute",
        ),
        ("<div class", "<button class", "expected </button>"),
        ("bar", "unknown", "unknown layout class"),
        (r#"name="action""#, r#"name={action}"#, "must be literal"),
    ] {
        site.write(path, &html.replace(original, replacement));
        reject(reason);
    }
    site.write(path, html);
    for (original, replacement, reason) in [
        ("5px", "-5px", "nonnegative px"),
        ("gap:$gap", "gap:$ink", "only paint may vary"),
        ("5px", "$gap", "cyclic"),
        ("@export $gap;", "", "installed exports"),
        ("background: primary", "width: 8px", "cannot change layout"),
        (
            ".action:hover { background: primary",
            ".action:selected:focus-visible:active { border: 1px solid warning",
            "cannot change layout",
        ),
        (
            ".action:hover",
            ".bar:hover:focus-visible",
            "pointer and focus states require a button",
        ),
        (
            ".action:selected",
            ".bar:busy:selected",
            "incompatible state ':selected' on <div>",
        ),
        (
            ".action:selected",
            ".bar:invalid:busy",
            "layout wrappers have no control state",
        ),
        ("color:$ink", "color:canvas-text", "invalid color"),
        ("color:$ink", "display:none", "passive decoration"),
        ("display:flex", "position:absolute", "stack"),
    ] {
        site.write(styles, &css.replace(original, replacement));
        reject(reason);
    }
    site.write(styles, css);
    site.write("App.studio.html", &app.replace("notice", "other"));
    reject("changes compiled structure");
    site.write(
        "App.studio.html",
        &app.replace("slot=\"summary\"", "slot=\"action\""),
    );
    reject("duplicate or invalid layout slot");
    site.write("App.studio.html", app);
    site.write(
        path,
        &html.replace(
            "<div class",
            &format!(
                "<div class=\"bar\"><span>{}</span></div><div class",
                "x".repeat(32768)
            ),
        ),
    );
    reject("one div root");
    site.write(
        path,
        &html.replace(
            "<slot name=\"action\"/>",
            &format!("<span>{}</span><slot name=\"action\"/>", "x".repeat(32768)),
        ),
    );
    reject("authoring data exceeds");
}

#[test]
fn pane_layout_binds_the_renderers_units_during_preparation_and_local_edits() {
    let site = Site::new();
    let root = site.0.join("site");
    let common = include_str!("../../site/layouts/common.scss");
    const INDEX: &str = "layouts/index.studio.html";
    const STYLES: &str = "layouts/common.scss";
    let first =
        r#"<layout key="first" label="First" templates="test.studio.html" styles="common.scss"/>"#;
    let second = r#"<layout key="additional" label="Additional" templates="test.studio.html" styles="common.scss extra.scss"/>"#;
    site.write("App.studio.html",r#"<bindings>prop panes: PaneLayout</bindings>
    <template><div layout="body"><div slot="setup" width={panes.setup}>Setup</div></div></template>"#);
    site.write(
        "layouts/test.studio.html",
        r#"<template name="body"><div><slot name="setup"/></div></template>"#,
    );
    site.write(INDEX, first);
    let invalid = [
        (
            "@export $rail-width;",
            "",
            "missing required layout export '$rail-width'",
        ),
        ("@export $ink;", "", "missing required layout export '$ink'"),
        (
            "$rail-width: 0px;",
            "$rail-width: 22%;",
            "'$rail-width' must use Pixels",
        ),
        (
            "$inspector-portion: 22%;",
            "$inspector-portion: 22px;",
            "'$inspector-portion' must use Fraction",
        ),
        (
            "$plot-columns: 3;",
            "$plot-columns: 3px;",
            "'$plot-columns' must use Number",
        ),
        (
            "@export $plot-ap;",
            "",
            "missing required layout export '$plot-ap'",
        ),
        (
            "$plot-gap: 1px;",
            "$plot-gap: 1%;",
            "'$plot-gap' must use Pixels",
        ),
        (
            "$plot-min-height: 180px;",
            "$plot-min-height: 180;",
            "'$plot-min-height' must use Pixels",
        ),
    ];
    for (from, to, reason) in invalid {
        assert!(common.contains(from));
        site.write(STYLES, &common.replace(from, to));
        let result = site.command().arg("--prepare").output().unwrap();
        let message = site.rejection(result, reason);
        assert!(message.contains("layouts/"), "{message}");
    }
    site.write(STYLES, common);
    let launch = site.prepare();
    let original = launch(&root);
    assert!(original.status.success(), "{}", errors(original));
    site.write(INDEX, &format!("{first}\n{second}"));
    site.write("layouts/extra.scss", "$rail-width: 70px;");
    let added = launch(&root);
    assert!(added.status.success(), "{}", errors(added));
    assert_ne!(original.stdout, added.stdout);
    site.write(
        "layouts/extra.scss",
        "$rail-width: 70px; $plot-gap: 3px; @theme dark { $plot-rate: #123456; }",
    );
    let palette = launch(&root);
    assert!(palette.status.success(), "{}", errors(palette));
    assert_ne!(added.stdout, palette.stdout);
    site.write("layouts/extra.scss", "$rail-width: 70%;");
    let rejected = launch(&root);
    assert!(!rejected.status.success());
    assert!(errors(rejected).contains("'$rail-width' must use Pixels"));
    site.write("layouts/extra.scss", "$rail-width: 70px;");
    for (from, to, reason) in invalid {
        site.write(STYLES, &common.replace(from, to));
        let rejected = launch(&root);
        assert!(!rejected.status.success());
        let message = errors(rejected);
        assert!(message.contains(reason), "{message}");
    }
}
