use super::*;

fn matches<'a>(index: &'a Index, kind: &str) -> Vec<&'a BTreeSet<Location>> {
    index
        .groups
        .iter()
        .filter_map(|((name, _), locations)| {
            (*name == kind && locations.len() >= 2).then_some(locations)
        })
        .collect()
}

#[test]
fn nested_and_same_line_siblings_keep_parent_order_and_exact_spans() {
    let mut index = Index::default();
    let pair = "<span>λ</span><hr />";
    let source = format!("<template>\n<div>{pair}{pair}</div>\n</template>");
    inspect(&mut index, "A.studio.html", &source).unwrap();
    inspect(
        &mut index,
        "B.studio.html",
        "<template><div><span>λ</span></div><hr /></template>",
    )
    .unwrap();
    index.sequences();
    let groups = matches(&index, "siblings");
    assert_eq!(groups.len(), 1);
    let width = pair.chars().count();
    let sites: Vec<_> = groups[0]
        .iter()
        .map(|site| (site.start, site.end))
        .collect();
    assert_eq!(
        sites,
        [
            ((2, 6), (2, 6 + width)),
            ((2, 6 + width), (2, 6 + 2 * width))
        ]
    );
}

#[test]
fn layout_structures_compare_normalized_classes_and_ordered_slots() {
    let mut index = Index::default();
    for (name, classes, second) in [
        ("sheet", "row command", "primary"),
        ("stage", "command row", "primary"),
        ("other", "command row", "tools"),
    ] {
        let file = format!("site/layouts/{name}.studio.html");
        let source = format!(
            r#"<template name="workspace">
                <div class="{classes}"><slot name="context" /><slot name="{second}" /></div>
            </template>"#
        );
        inspect(&mut index, &file, &source).unwrap();
    }
    index.sequences();
    for kind in ["siblings", "subtree"] {
        let sites = matches(&index, kind);
        assert!(sites.iter().any(|group| group.len() == 2));
        assert!(
            sites
                .iter()
                .all(|group| group.iter().all(|site| !site.file.contains("other")))
        );
    }
}

#[test]
fn scoped_aliases_and_complete_adjacent_sequences() {
    let mut index = Index::default();
    let mut ends = BTreeMap::new();
    for (file, alias, owner, attrs) in [
        ("Foo", "edit", "input", r#"class="a b" disabled={false}"#),
        ("Bar", "set", "input", r#"disabled={false} class="b a""#),
        ("Other", "set", "page", r#"class="a b" disabled={false}"#),
    ] {
        let source = format!(
            r#"<bindings>{owner} {alias}: Editor
          input results: Results
          prop name: Text
          prop height: U32
        </bindings>
        <template>
          <div><button {attrs} on:press={{{alias}.apply()}}>Apply</button>
            <span>{{{alias}.status}}</span><hr /></div>
        </template>"#
        );
        let path = format!("{file}.studio.html");
        let (prefix, _) = source.split_once("</div>").unwrap();
        ends.insert(
            path.clone(),
            (
                prefix.lines().count(),
                prefix.lines().last().unwrap().chars().count() + 1,
            ),
        );
        inspect(&mut index, &path, &source).unwrap();
    }
    index.sequences();
    for kind in ["siblings", "capabilities", "subtree"] {
        let groups = matches(&index, kind);
        assert_eq!(groups.len(), 1, "{kind}");
        assert_eq!(groups[0].len(), 2);
        assert!(groups[0].iter().all(|site| !site.file.starts_with("Other")));
    }
    assert!(
        matches(&index, "siblings")[0]
            .iter()
            .all(|site| site.end == ends[site.file.as_ref()])
    );
    assert!(
        matches(&index, "bindings")
            .iter()
            .any(|sites| sites.len() == 3)
    );
}

#[test]
fn style_scopes_use_the_parsed_breakpoint_and_selector_states() {
    let mut index = Index::default();
    let local = r#"<template><span>🍀</span></template><style>
        .sample { color: red; height: 8px; &:hover { color: green; } }
        @container (min-width: 190px) { .sample { width: 12px; } }
    </style>"#;
    let sheet = ".base { color:red;height:8px; } .base:hover { color: green; }
    @container (min-width: 190.0px) { .base { width: 12px; } }";
    let metadata = inspect(&mut index, "Local.studio.html", local).unwrap();
    assert!(metadata.contains(r#""embedded":true"#));
    assert!(metadata.contains(r#""min_width":190"#));
    let repeated = inspect(
        &mut Index::default(),
        "nested.scss",
        ".a:hover { &:focus-visible:hover:active { color: primary; opacity: 1; } }",
    )
    .unwrap();
    assert!(repeated.contains(
        r#""selector":".a:active:focus-visible:hover:hover","min_width":null,"declarations":2"#
    ));
    inspect(&mut index, "shared.scss", sheet).unwrap();
    let different = sheet
        .replace("190.0", "191")
        .replace(":hover", ":disabled")
        .replace("red", "blue");
    inspect(&mut index, "other.scss", &different).unwrap();
    for kind in ["breakpoint", "declarations", "style-family"] {
        let groups = matches(&index, kind);
        assert_eq!(groups.len(), 1, "{kind}");
        assert_eq!(groups[0].len(), 2);
        assert!(groups[0].iter().all(|site| !site.file.starts_with("other")));
    }
}

#[test]
fn browser_sass_reaches_the_style_detectors_and_site_sources_remain_strict() {
    let sheet = "@mixin chip { padding: 2px; }\n.item { @include chip; }";
    let mut index = Index::default();
    let metadata = inspect(&mut index, "examples/controls.scss", sheet).unwrap();
    assert!(metadata.contains(r#""language":"sass""#));
    assert!(metadata.contains(r#""meaningful_lines":[1, 2]"#));
    assert!(metadata.contains(&format!(r#""css":{}"#, json(sheet))));
    assert!(
        inspect(
            &mut index,
            "src/frontend/iced/site/layouts/controls.scss",
            sheet
        )
        .is_err()
    );
    let module = format!("<template></template>\n<style>{sheet}</style>");
    assert!(inspect(&mut index, "Panel.studio.html", &module).is_err());
}

#[test]
fn parsing_fails_before_any_partial_evidence_is_returned() {
    for (path, body, reason) in [
        (
            "A.studio.html",
            "<template><span></div></template>",
            "expected </span>",
        ),
        (
            "B.studio.html",
            "<template></template>\n<style>.a { bogus: 1; }</style>",
            "unknown or misplaced",
        ),
        ("C.scss", ".a { &:hover { width: 8px; }", "missing '}'"),
        (
            "D.studio.html",
            r#"<template><input type="fake"/></template>"#,
            "unsupported input",
        ),
    ] {
        let stream = format!("0 ok.scss\n{} {path}\n{body}", body.len());
        let error = analyze(stream.as_bytes()).unwrap_err();
        assert!(error.contains(path) && error.contains(reason), "{error}");
    }
    assert!(analyze(&b"42 missing.scss\n"[..]).is_err());
    assert!(analyze(&b"0 same.scss\n0 same.scss\n"[..]).is_err());
}

#[test]
fn comments_stay_out_of_meaningful_source_lines() {
    let body = r#"<template>
      <!-- comment -->
      <span>{"<!-- literal -->"}</span>
    </template>
    <controller>
      // comment
      action live() {}
    </controller>
    <style>
      /* comment */
      .role { display: flex; }
    </style>"#;
    let stream = format!("{} Has spaces.studio.html\n{body}", body.len());
    let evidence = analyze(stream.as_bytes()).unwrap();
    assert!(evidence.contains(r#""meaningful_lines":[3, 7, 11]"#));
}
