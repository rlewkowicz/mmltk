"""Exercise release and failure paths without creating an indexable preview in the checkout."""

from contextlib import chdir
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/docs"))
from validate import VERIFICATION, audit, fingerprint, release_tree

sys.path.insert(0, str(ROOT / "tools/docs/coverage"))
CHECK = runpy.run_path(str(ROOT / "tools/docs/coverage/check"))


class Publication(unittest.TestCase):
    def test_native_type_owners(self):
        from project import record
        for kind in ("enum", "record"):
            decl = dict(file="forward.h", line=1, column=1, name="State", kind=kind, language="C++",
                        definition=False, signature="enum class State" if kind == "enum" else "struct State",
                        access="internal", qualified="app::State", evidence=[], brief="", description="")
            body = decl | dict(definition=True, file="state.cpp", evidence=["gcc-1"])
            article = record([decl.copy(), body.copy()])
            self.assertEqual(article["file"], "state.cpp")
            self.assertEqual(len(article["origins"]), 2)
            documented = record([decl | {"brief": "State shared by workers."}, body.copy()])
            self.assertEqual(documented["file"], "forward.h")
            self.assertNotEqual(article["id"], documented["id"])
            self.assertEqual(record([decl.copy()])["file"], "forward.h")

    def test_package_contracts(self):
        from dma import COMPANION, records
        from scripts import dma_items
        from sources import DMA
        with tempfile.TemporaryDirectory() as scratch, chdir(scratch):
            Path(DMA).mkdir(parents=True)
            COMPANION.parent.mkdir()
            package = {
                "forward.h": "struct State;\nstruct Outside;\nint ready(void);\n",
                "record.h": "struct State { int enabled; };\nstruct Outside;\n",
                "owner.h": '#ifndef OWNER_H\n#define OWNER_H\n#include "forward.h"\n#include "record.h"\n#endif\n',
                "owner.c": '#include "owner.h"\n#define LIMIT 1\nstatic int scale;\n'
                           'int ready(void) { struct State; return LIMIT; }\n',
                "other.c": "struct State { int local; };\n#define LIMIT 2\nstatic int scale;\n",
            }
            files, items = {}, []
            for name, source in package.items():
                file = DMA + name
                Path(file).write_text(source)
                files[file] = "C"
                items.extend(dma_items(file, source.encode(), "C"))
            forward = DMA + "forward.h:1:State"
            body = DMA + "record.h:1:State"
            comment = {"brief": "Readiness of the active worker."}
            COMPANION.write_text(json.dumps({forward: comment}))
            errors = []
            output = list(records(items, files, errors, required=True))
            self.assertEqual(errors, [])
            self.assertEqual(2, sum(r["name"] == "Outside" for r, _ in output))
            self.assertEqual(3, sum(r["name"] == "State" for r, _ in output))
            for name in ("LIMIT", "scale"):
                self.assertEqual(2, sum(r["name"] == name for r, _ in output))
            ready, = [r for r, _ in output if r["name"] == "ready"]
            self.assertEqual(ready["file"], DMA + "forward.h")
            self.assertEqual(len(ready["origins"]), 2)
            article, = [r for r, _ in output if r["brief"]]
            self.assertEqual(article["file"], DMA + "record.h")
            self.assertEqual(article["brief"], comment["brief"])
            self.assertEqual(len(article["origins"]), 2)

            # Replay through the separate coverage traversal. A complete-looking
            # article that loses its forward declaration must still be rejected.
            out = Path("build/docs")
            corpus = out / "native"
            corpus.mkdir(parents=True)
            (corpus / "unresolved.json").write_text("[]")
            (corpus / "accepted.json").write_text("[]")
            (corpus / "corpus.json").write_text(json.dumps([
                dict(compiler=compiler, id="fixture") for compiler in ("clang", "gcc")]))
            (out / "native.jsonl").write_text("")
            _, expected = CHECK["inventory"](files, errors, {}, [])
            for complete in (True, False):
                if not complete:
                    article["origins"].pop()
                stream = "".join(json.dumps(record) + "\n" for record, _ in output)
                for file in ("other.jsonl", "symbols.jsonl"):
                    (out / file).write_text(stream)
                compared, matched = CHECK["compare"](files, expected, errors)
                if complete:
                    self.assertEqual(errors, [])
                    self.assertEqual(matched, len(items))
                    self.assertEqual(len(compared), len(items) - 2)
                else:
                    self.assertLess(matched, len(items))
                    self.assertTrue(any("merged origins" in entry for entry in errors))
            COMPANION.write_text(json.dumps({body: comment}))
            by_body = [r for r, _ in records(items, files, []) if r["brief"]]
            self.assertEqual(by_body[0]["id"], article["id"])
            COMPANION.write_text(json.dumps({forward: comment, body: comment, "unknown": comment}))
            errors.clear()
            list(records(items, files, errors))
            self.assertTrue(any("duplicate companion" in entry for entry in errors))
            self.assertTrue(any("stale companion" in entry for entry in errors))
            COMPANION.write_text(json.dumps({body: {"brief": []}}))
            with self.assertRaisesRegex(ValueError, "invalid companion"):
                list(records(items, files, []))
            COMPANION.write_text("{}")
            Path(DMA + "owner.h").write_text(package["owner.h"] + '#include "other.c"\n')
            with self.assertRaisesRegex(ValueError, "conflicting package tag definitions"):
                list(records(items, files, []))


    def test_template_owners(self):
        from native import connected
        declaration = dict(file="decode.h", qualified="app::decode", kind="function",
                           signature="template<class T> bool decode(const T value);",
                           definition=False, evidence=[])
        definition = declaration | dict(signature="template<class T> bool decode(T data)",
                                        definition=True, evidence=["gcc-1"])
        self.assertTrue(connected([declaration, definition]))
        for change in (dict(file="other.h"), dict(qualified="other::decode"), dict(evidence=[]),
                       dict(signature="template<class T> bool decode(T& data)")):
            self.assertFalse(connected([declaration, definition | change]))
        self.assertFalse(connected([declaration, definition, definition | dict(evidence=["gcc-2"])]))

    def test_namespace_exports(self):
        observations = runpy.run_path(str(ROOT / "tools/docs/native/extract"))["gcc_observations"]
        opening = ("10 11", "common.h", "app", "app", "namespace", "internal", "", "scope")
        exported = (*opening[:5], "public", *opening[6:])
        other = (opening[0], "other.h", *opening[2:])
        member = (*opening[:4], "function", *opening[5:])
        alternate = (*member[:5], "public", *member[6:])
        separate = {exported, other, member, alternate}
        rows = {"\t".join(site) for site in separate | {opening}}
        self.assertEqual(set(observations(rows)), separate)

    def test_callable_shapes(self):
        from project import callable_shape
        from sources import parser
        from rust import declarations
        data = b"const State& get(int, void (*done)(int) = nullptr);"
        node = parser("cpp").parse(data).root_node.named_children[0]
        self.assertEqual(callable_shape(data, node, node.child_by_field_name("declarator")), {
            "result_type": "const State&",
            "formals": [{"name": "", "syntax": "int"},
                        {"name": "done", "syntax": "void (*done)(int) = nullptr"}],
        })
        method, = declarations("state.rs", b"pub fn get(key: usize) -> Option<Value> { None }", "Rust")
        self.assertEqual(method.formals, ({"name": "key", "syntax": "key: usize"},))
        self.assertEqual(method.result_type, "Option<Value>")

    def test_rust_signatures(self):
        from rust import declarations
        source = b"""pub struct Message(
    /// Diagnostic text.
    pub String,
);
macro_rules! number {
    ($ty:ty) => { /// Number contract.
        impl Encode for $ty {}
    };
}
"""
        message, field, rule = declarations("protocol.rs", source, "Rust")
        self.assertEqual("Diagnostic text.", field.docs)
        self.assertEqual("pub struct Message(\n    pub String,\n);", message.signature)
        self.assertEqual("macro_rules! number { ($ty:ty) => … }", rule.signature)

    def test_rust_macro_contracts(self):
        from rust import declarations
        source = b"""macro_rules! phases {
    (Workflows($step:ty) $class:ident; $($owner:ident { $($fields:tt)* })+) => {
        //// State transitions. Ignore fn ghost, enum Hidden and const NOT_AN_ITEM.
        enum Phase { Workflows($step), $($($fields)*)+ }
    };
}
phases! {
    //// Current workflow.
    Workflows(
        //// Active step.
        workflows::Step
    ) Work;
    User {
        //// Last point.
        Point(
            //// Horizontal position.
            u16,
            //// Vertical position.
            u32
        ),
        //// Current selection.
        Selected {
            //// Row index.
            index: usize,
            //// Visibility.
            visible: bool
        },
    }
}
macro_rules! keys {
    ($kind:ident { $($key:ident => $name:literal),+ }) => {
        /* fn hidden and enum Bogus */
        enum $kind { $($key),+ }
    };
}
keys!(
    //// Ignore const Fake in argument prose.
    Size {
        //// Scale for labels.
        Label => "label"
    }
);
keys!(Color {
    //// Fill for the panel.
    Panel => "panel"
});
thread_local! {
    /*
    static Fake: u8 = 0;
    */
    static LEVEL: u8 = 1;
}
"""
        entries = list(declarations("state.rs", source, "Rust"))
        expected = [(1, "phases"), (4, "Phase"), (9, "Workflows"), (11, "0"),
                    (15, "Point"), (17, "0"), (19, "1"), (22, "Selected"),
                    (24, "index"), (26, "visible"), (30, "keys"), (33, "Size"),
                    (40, "Label"), (33, "Color"), (45, "Panel"), (51, "LEVEL")]
        self.assertCountEqual(expected, [(item.line, item.name) for item in entries])
        self.assertCountEqual(expected, CHECK["rust_inventory"]("state.rs", source))
        sites = {(item.line, item.name): item for item in entries}
        self.assertEqual("Current workflow.", sites[9, "Workflows"].docs)
        self.assertEqual("Workflows(\n        workflows::Step\n    )", sites[9, "Workflows"].signature)
        self.assertEqual("Point(\n            u16,\n            u32\n        )", sites[15, "Point"].signature)
        self.assertEqual("Selected {\n            index: usize,\n            visible: bool\n        }",
                         sites[22, "Selected"].signature)
        self.assertEqual(["Active step.", "Horizontal position.", "Vertical position.", "Row index.", "Visibility."],
                         [item.docs for item in entries if item.kind == "struct_field"])
        self.assertEqual(["workflows::Step", "u16", "u32", "index: usize", "visible: bool"],
                         [item.signature for item in entries if item.kind == "struct_field"])
        self.assertEqual(((1, 6), (7, 29)), sites[9, "Workflows"].expansion)
        self.assertEqual(((30, 35), (36, 42)), sites[33, "Size"].expansion)
        self.assertEqual(((30, 35), (43, 46)), sites[33, "Color"].expansion)
        self.assertEqual("Scale for labels.", sites[40, "Label"].docs)
        self.assertEqual("Fill for the panel.", sites[45, "Panel"].docs)


    def test_reexport_documentation(self):
        documented = CHECK["documented"]
        alias = dict(language="Rust", kind="use", brief="", description="", links=["definition"])
        owner = dict(language="Rust", kind="struct", brief="A decoded protocol message.", description="")
        self.assertTrue(documented(alias, {"definition": owner}))
        for records in ({}, {"definition": alias}, {"definition": owner | {"brief": "TODO"}}):
            self.assertFalse(documented(alias, records))
        self.assertFalse(documented(alias | {"links": []}, {}))
        self.assertFalse(documented(alias | {"kind": "function"}, {"definition": owner}))

    def test_reflection_documentation(self):
        api = CHECK
        registration = dict(id="native-reg", kind="function", language="C++",
                            qualified="screen::materialized_field_policies", name="materialized_field_policies",
                            signature="MMLTK_REFLECT_FIELDS(State)", origins=[dict(evidence=["gcc-1"])],
                            brief="", description="")
        macro = dict(id="native-fields", kind="macro", language="C++", qualified="MMLTK_REFLECT_FIELDS",
                     brief="Expose field policies through argument-dependent lookup.", description="")
        state = dict(id="native-state", kind="record", language="C++", qualified="screen::State",
                     brief="Current screen selection.", description="")
        unrelated = state | dict(id="native-session", qualified="session::State")
        owners = {item["id"]: item for item in (macro, state, unrelated)}
        links = dict(api["registration_links"]([registration, *owners.values()]))
        self.assertEqual(links, {"native-reg": ["native-state", "native-fields"]})
        linked = registration | dict(links=links["native-reg"])
        self.assertTrue(api["documented"](linked, owners))
        for owner in (macro, state):
            self.assertFalse(api["documented"](linked, owners | {owner["id"]: owner | dict(brief="TODO")}))
        for missing in ([macro, unrelated], [state], [state, macro, state]):
            self.assertEqual(list(api["registration_links"]([registration, *missing])), [])

    def test_release(self):
        with tempfile.TemporaryDirectory() as scratch:
            checkout = Path(scratch)
            for name in ("src", "tools"):
                (checkout / name).symlink_to(ROOT / name, target_is_directory=True)
            for name in ("docs", "website", "third_party/iced-fluent-theme/assets/font"):
                shutil.copytree(ROOT / name, checkout / name, ignore=shutil.ignore_patterns("published"))
            (checkout / "website/assets/debug.log").write_text("local only")
            (checkout / "docs/screenshots/unlinked.webp").write_text("unused")
            out = checkout / "build/docs"
            out.mkdir(parents=True)
            sample = {
                "name": "visit", "qualified": "mmltk::visit",
                "file": "src/common/concurrency/worker_pool.h", "line": 1,
                "kind": "function", "language": "C++", "access": "internal", "interface": True,
                "result_type": "bool",
                "brief": "Visit a worker slot.", "description": "Return before </script> & <done>.",
                "params": [{"name": "index", "description": "Zero-based worker slot."}],
                "returns": "Whether the slot is idle.",
            }
            symbols = out / "symbols.jsonl"
            records = [sample | {"id": typ, "signature": f"bool visit({typ} index)",
                                 "formals": [{"name": "index", "syntax": f"{typ} index"}]}
                       for typ in ("int", "long")]
            protocol = dict(language="Rust", name="Envelope", line=1, access="public", description="")
            records += [
                protocol | dict(id="envelope", kind="struct", qualified="protocol::cbor::Envelope",
                                signature="pub struct Envelope", file="src/frontend/iced/src/protocol/cbor.rs",
                                brief="A decoded protocol message."),
                protocol | dict(id="export", kind="use", qualified="protocol::Envelope",
                                signature="pub use cbor::Envelope;", file="src/frontend/iced/src/protocol/mod.rs",
                                links=["envelope"], brief=""),
            ]
            payload = dict(language="Rust", line=1, access="internal", description="",
                           file="src/frontend/iced/src/protocol/cbor.rs")
            records.extend([
                payload | dict(id="value", kind="struct_field", qualified="protocol::Message::Text::0",
                               name="0", signature="String", parent_id="text", brief="The received string."),
                payload | dict(id="text", kind="variant", qualified="protocol::Message::Text",
                               name="Text", signature="Text(String)", parent_id="msg", brief="A text message."),
                payload | dict(id="msg", kind="enum", qualified="protocol::Message", name="Message",
                               signature="pub enum Message", brief="A received message."),
            ])
            symbols.write_text("".join(json.dumps(record) + "\n" for record in records))
            renderer = ["cargo", "run", "--quiet", "--locked", "--manifest-path",
                        str(ROOT / "tools/docs/site/Cargo.toml")]
            env = os.environ.copy()
            env.pop("MMLTK_DOCS_PREVIEW", None)
            subprocess.run(renderer, cwd=checkout, env=env, check=True)
            site = out / "site"
            container = "https://www.googletagmanager.com/"
            loader = f'<script async src="{container}gtm.js?id=GTM-NSSFT7WQ"></script>'
            fallback = f'<body><noscript><iframe src="{container}ns.html?id=GTM-NSSFT7WQ"'
            proof = site / VERIFICATION.lstrip("/")
            self.assertEqual(proof.read_bytes(), (checkout / "website" / proof.name).read_bytes())
            self.assertNotIn(proof.name, (site / "sitemap.xml").read_text())
            for path in site.rglob("*.html"):
                if path == proof:
                    continue
                page = path.read_text()
                head = page.split("</head>")[0]
                self.assertEqual(head.count('name="google-site-verification"'), int(path == site / "index.html"), path)
                self.assertEqual(page.count(loader), 1, path)
                self.assertIn(loader, head, path)
                self.assertEqual(page.count(fallback), int(path == site / "index.html"), path)
            self.assertFalse((site / "assets/debug.log").exists())
            self.assertFalse((site / "docs/screenshots/unlinked.webp").exists())
            subprocess.run(["pagefind", "--site", str(site), "--quiet"], check=True)
            report = audit(site, False)
            self.assertEqual(report["errors"], [])
            index = json.loads((site / "pagefind/pagefind-entry.json").read_text())
            self.assertEqual(index["languages"]["en"]["page_count"], report["pages"])
            self.assertTrue(audit(site, True)["errors"])
            self.assertIn('href="/"', (site / "index.html").read_text())
            self.assertIn('href="/api/"', (site / "index.html").read_text())
            self.assertIn('href="/api/groups/src/common/concurrency/"', (site / "api/files/index.html").read_text())
            overview = (site / "docs/architecture.html").read_text()
            self.assertIn('href="/api/src/common/concurrency/worker_pool.h.html"', overview)
            self.assertIn('/blob/main/src/common/concurrency/parallel_range.h"', overview)
            alias = (site / "api/src/frontend/iced/src/protocol/mod.rs.html").read_text()
            self.assertIn("<h3>Original declaration</h3>", alias)
            addresses = json.loads((out / "rendered.json").read_text())
            self.assertIn(f'href="/{addresses["envelope"]}"', alias)
            for key in ("msg", "text", "value"):
                self.assertEqual(addresses[key].split("#")[0], "api/frontend/message.html")
            message = (site / "api/frontend/message.html").read_text()
            self.assertEqual(message.count("data-symbol-id"), 3)
            self.assertIn("<h3>Payload</h3>", message)
            self.assertEqual(addresses["envelope"].split("#")[0], "api/frontend/envelope.html")
            api = site / "api/shared/visit.html"
            source = (site / ("api/" + sample["file"] + ".html")).read_text()
            for key in ("int", "long"):
                self.assertEqual(addresses[key].split("#")[0], "api/shared/visit.html")
                self.assertIn(f'href="/{addresses[key]}"', source)
            self.assertNotEqual(addresses["int"], addresses["long"])
            self.assertNotIn("data-symbol-id", source)
            self.assertIn('href="/api/shared/visit.html"', (site / "api/shared/concurrency/index.html").read_text())
            text = api.read_text()
            self.assertIn("&lt;/script&gt; &amp; &lt;done&gt;", text)
            self.assertEqual(text.count('<h2 id="overloads">Overloads</h2>'), 1)
            self.assertEqual(text.count('data-argument="index"'), 2)
            self.assertEqual(text.count('class="result"'), 2)
            errors, seen = [], set()
            parser = CHECK["Articles"](str(api.relative_to(site)), addresses,
                                       {row["id"]: row for row in records}, seen, errors)
            parser.feed(text)
            parser.close()
            self.assertEqual(errors, [])
            self.assertEqual(seen, {"int", "long"})
            self.assertIn("Zero-based worker slot.", text)
            self.assertIn("Whether the slot is idle.", text)
            before = fingerprint([api])
            audited_tree = release_tree(site)
            self.assertEqual(release_tree(site), audited_tree)
            api.write_text(text + '<a href="/#missing">Bad fragment</a><a href="/api/index.html">Alias</a>'
                            '<a href="https://github.com/rlewkowicz/mmltk/blob/main/missing.h">Source</a>')
            self.assertNotEqual(fingerprint([api]), before)
            self.assertNotEqual(release_tree(site), audited_tree)
            proof.write_text("wrong ownership token")
            (site / "core.57").touch()
            (site / "leak").symlink_to(symbols)
            (site / "extra.html").write_text("<title>Unreachable</title>")
            (site / "sitemap.xml").write_text("<urlset/>")
            issues = "\n".join(audit(site, False)["errors"])
            for match in ("missing /index.html#missing", "index alias", "/core.57", "/leak", "unreachable",
                          "sitemap", "missing source missing.h", "invalid ownership proof"):
                self.assertIn(match, issues)
            subprocess.run(renderer, cwd=checkout, env=env | {"MMLTK_DOCS_PREVIEW": "1"}, check=True)
            self.assertFalse(proof.exists())
            for path in site.rglob("*.html"):
                page = path.read_text()
                self.assertNotIn(container, page, path)
                self.assertNotIn('name="google-site-verification"', page, path)
            symbols.write_text(json.dumps(sample | {"id": "bad", "signature": "void visit()",
                                                     "file": "../escape"}) + "\n")
            failed = subprocess.run(renderer, cwd=checkout, env=env, capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"Invalid source path", failed.stderr)
            symbols.write_text(json.dumps(records[0]) + "\n")
            shot = checkout / "docs/screenshots/live.webp"
            shot.unlink()
            shot.symlink_to(ROOT / "docs/screenshots/live.webp")
            failed = subprocess.run(renderer, cwd=checkout, env=env, capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"Expected regular asset", failed.stderr)


if __name__ == "__main__":
    unittest.main()
