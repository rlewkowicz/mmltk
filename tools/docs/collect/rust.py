"""Reconcile private and hidden rustdoc evidence with authored Rust syntax."""

from collections import defaultdict
from dataclasses import dataclass
from functools import cache
from pathlib import Path
import json
import os
import re
import subprocess

from scripts import syntax
from sources import Declaration, OUTPUT, docs_before, erased, nodes, production, text


## Rustdoc's item roles corresponding to the named Rust syntax nodes.
ROLES = {
    "struct_item": "struct", "enum_item": "enum", "union_item": "union", "trait_item": "trait",
    "mod_item": "module", "function_item": "function", "function_signature_item": "function",
    "static_item": "static", "const_item": "constant", "type_item": "type_alias",
    "associated_type": "assoc_type", "enum_variant": "variant", "field_declaration": "struct_field",
    "macro_definition": "macro", "use_declaration": "use",
}


@dataclass
class RustDeclaration(Declaration):
    """Track conditions and both spelling sites for compiler-generated item spans."""

    ## Declaration availability after applying cfg on all enclosing blocks.
    targets: tuple = ()
    ## The rule and invocation line ranges for a declarative macro.
    expansion: tuple = ()
    ## A module path override is relative to its declaring source.
    module_path: str = ""
    ## Written inputs and output type, retaining receivers and lifetime bounds.
    formals: tuple = ()
    ## Explicit output after the function arrow, absent for an implicit unit result.
    result_type: str = ""


@cache
def conditions(expression):
    """Return the production target set satisfying a nested cfg predicate."""
    tokens = iter(re.findall(r'\w+(?:="[^"]*")?|[(),]', expression))
    all_targets = {"host", "wasm"}

    def evaluate(word):
        """Evaluate boolean predicates with test and compile-fail features off."""
        if word in {"test", 'feature="compile-fail-tests"', "false"}:
            return set()
        if word == 'target_arch="wasm32"':
            return {"wasm"}
        if word == "true":
            return all_targets
        if word not in {"all", "any", "not"} or next(tokens, None) != "(":
            raise ValueError(f"unsupported cfg({expression})")
        parts = []
        for token in tokens:
            if token == ")":
                break
            if token != ",":
                parts.append(evaluate(token))
        else:
            raise ValueError(f"unterminated cfg({expression})")
        if word == "not":
            part, = parts
            return all_targets - part
        return all_targets.intersection(*parts) if word == "all" else set().union(*parts)

    targets = evaluate(next(tokens, ""))
    if next(tokens, None) is not None:
        raise ValueError(f"trailing cfg input {expression}")
    return targets


def attributes(node):
    """Read outer attributes without crossing an adjacent declaration."""
    prev = node.prev_named_sibling
    while prev and prev.type in {"attribute_item", "line_comment", "block_comment"}:
        if prev.type == "attribute_item":
            yield re.sub(r"\s+", "", text(prev))
        prev = prev.prev_named_sibling


def active(attrs, targets):
    """Restrict nested branches to targets where their parent participates."""
    for attr in attrs:
        if attr == "#[test]":
            return set()
        if attr.startswith("#[cfg("):
            targets = targets & conditions(attr[6:-2])
    return targets


def rust_tree(file, data):
    """Read edition-2024 foreign blocks with the earlier grammar's byte spans."""
    masked = re.sub(rb'\bunsafe(?=\s+extern\s+"C"\s*\{)', b"      ", data)
    return syntax(file, masked, "rust")


def use_names(node):
    """Pair rustdoc's source token with the published name for each import."""
    if node.type in {"scoped_use_list", "use_list"}:
        for child in node.named_children:
            if child.type not in {"line_comment", "block_comment"} and (
                    node.type == "use_list" or child.type == "use_list"):
                yield from use_names(child)
    elif node.type == "use_as_clause":
        source = node.child_by_field_name("path")
        yield source.child_by_field_name("name") or source, text(node.child_by_field_name("alias"))
    elif node.type == "self" and node.parent.type == "use_list":
        path = node.parent.parent.child_by_field_name("path")
        yield node, text(path).split("::")[-1]
    else:
        name = node.child_by_field_name("name") or node
        yield name, text(name)


@cache
def private_imports(file):
    """Identify ordinary private references even when rustdoc calls them crate-restricted."""
    root = rust_tree(file, Path(file).read_bytes())
    by_line = defaultdict(list)
    for item in nodes("rust", root, "use_declaration"):
        if visibility(item) == "private":
            first = item.start_point
            last = item.end_point
            for line in range(first.row + 1, last.row + 2):
                by_line[line].append(((first.row + 1, first.column + 1), (last.row + 1, last.column + 1)))
    return by_line


def macro_code(node):
    """Mask comments in unexpanded Rust probes without moving any token or line boundary."""
    code = bytearray(node.text)
    for comment in nodes("rust", node, "line_comment block_comment"):
        begin = comment.start_byte - node.start_byte
        code[begin:begin + len(comment.text)] = erased(comment.text)
    return bytes(code)


def macro_tokens(node, *, named=False):
    """Read a macro's arguments and separators in order, ignoring comments between them."""
    children = node.named_children if named else node.children
    return [part for part in children if part.type not in {"line_comment", "block_comment"}]


def rule_tree(file, data, definition):
    """Parse actual enum and impl headers in a rule before substituting its arguments."""
    rule, = [child for child in definition.named_children if child.type == "macro_rule"]
    body = rule.child_by_field_name("right")
    result = bytearray(erased(data[:body.start_byte+1]) + data[body.start_byte+1:body.end_byte-1])
    for repeat in nodes("rust", body, "token_repetition"):
        if repeat.parent == body:
            # The primitive conversion rules repeat complete impl blocks.
            result[repeat.start_byte:repeat.start_byte+2] = b"  "
            result[repeat.end_byte-2:repeat.end_byte] = b"  "
        else:
            # Repetition inside a body contributes values or variant arguments.
            # Variant declarations are parsed separately at their use sites.
            result[repeat.start_byte:repeat.end_byte] = erased(repeat.text)
    source = bytes(result).replace(b"$", b"_")
    return syntax(file, source, "rust")


def variant_tree(file, data, definition, macro, args):
    """Parse the enum column of a catalog with field and tuple syntax left intact."""
    source = bytearray(erased(data[:args.end_byte]))
    source[definition.start_byte:definition.start_byte+7] = b"enum E{"

    def include(first, last):
        """Retain the complete authored variant, replacing only its surrounding grammar."""
        source[first.start_byte:last.end_byte] = data[first.start_byte:last.end_byte]
        source[last.end_byte] = ord(",")

    groups = [args]
    if macro in {"keys", "phases"}:
        groups = [part for part in args.named_children if part.type == "token_tree"
                  and part.text.startswith(b"{")]
    if macro == "phases":
        first, fields = macro_tokens(args, named=True)[:2]
        include(first, fields)
    for group in groups:
        if macro == "phases":
            source[group.start_byte+1:group.end_byte-1] = group.text[1:-1]
            continue
        first = True
        for part in macro_tokens(group)[1:-1]:
            if first and part.type == "identifier":
                include(part, part)
            first = part.type == (";" if macro == "charts" else ",")
    root = syntax(file, bytes(source) + b"}", "rust")
    return root.named_children[0].child_by_field_name("body")


def visibility(node):
    """Classify declared visibility before rustdoc provides the reachable access path."""
    marker = next((text(c) for c in node.named_children if c.type == "visibility_modifier"), "")
    return "public" if marker == "pub" else "internal" if marker else "private"


def macro_sites(file, data, definitions, node, owner, entry):
    """Associate macro body declarations with their concrete types and invocation spans."""
    macro = text(node.child_by_field_name("macro")).split("::")[-1]
    args = macro_tokens(node, named=True)[-1]
    if macro == "thread_local":
        contents = erased(data[:args.start_byte + 1]) + args.text[1:-1]
        for site in syntax(file, contents, "rust").named_children:
            if site.type == "static_item":
                if active(attributes(site), {"host", "wasm"}):
                    yield entry(site, site.child_by_field_name("name"), "static", owner,
                                "", visibility(site),
                                expansion=((node.start_point.row + 1, node.end_point.row + 1),))
            elif site.type not in {"attribute_item", "line_comment", "block_comment"}:
                raise ValueError(f"unclassified thread_local! input {site.type}")
        return
    if macro not in definitions:
        return
    definition = definitions[macro]
    expansion = ((definition.start_point.row + 1, definition.end_point.row + 1),
                 (node.start_point.row + 1, node.end_point.row + 1))
    arguments = macro_tokens(args, named=True)
    if macro.endswith("_value_accessor"):
        yield entry(node, arguments[0], "function", owner, "", "public", expansion=expansion)
        return
    tree = rule_tree(file, data, definition)
    inputs = [text(part) for part in arguments if part.type in {"identifier", "primitive_type"}]
    enum = next((item for item in tree.named_children if item.type == "enum_item"), None)
    if enum:
        ident = enum.child_by_field_name("name")
        label = inputs[0] if macro == "keys" else text(ident)
        yield entry(enum, ident, "enum", owner, "", visibility(enum), label, expansion=expansion)
        variants = variant_tree(file, data, definition, macro, args)
        scope = owner + "::" + label
        for variant in variants.named_children:
            if variant.type != "enum_variant":
                continue
            name = variant.child_by_field_name("name")
            yield entry(variant, name, "variant", scope, "", visibility(enum), expansion=expansion)
            fields = variant.child_by_field_name("body")
            if not fields:
                continue
            parent = scope + "::" + text(name)
            if fields.type == "ordered_field_declaration_list":
                for index, field in enumerate(fields.children_by_field_name("type")):
                    yield entry(field, field, "struct_field", parent, "", visibility(enum),
                                str(index), expansion=expansion)
            else:
                for field in fields.named_children:
                    if field.type == "field_declaration":
                        yield entry(field, field.child_by_field_name("name"), "struct_field",
                                    parent, "", visibility(enum), expansion=expansion)
        inputs = [label]
    for impl in (item for item in tree.named_children if item.type == "impl_item"):
        body = impl.child_by_field_name("body")
        spelling = data[impl.start_byte:body.start_byte].decode().strip()
        for concrete in inputs:
            scope = owner + "::" + re.sub(r"\$\w+", concrete, spelling)
            for member in body.named_children:
                if member.type in {"attribute_item", "line_comment", "block_comment"}:
                    continue
                role = {"const_item": "assoc_const", "function_item": "function",
                        "type_item": "assoc_type"}[member.type]
                yield entry(member, member.child_by_field_name("name"), role, scope,
                            "", visibility(member), expansion=expansion)


def binding_site(node, attrs, owner):
    """Follow an extern item through its wasm-bindgen attribute and explicit method receiver."""
    block = node.parent.parent
    attr = block.prev_named_sibling
    while attr and attr.type in {"attribute_item", "line_comment", "block_comment"}:
        if attr.type == "attribute_item" and b"wasm_bindgen" in attr.text:
            break
        attr = attr.prev_named_sibling
    if not attr:
        raise ValueError(f"missing wasm-bindgen attribute at line {block.start_point.row + 1}")
    if any(re.search(r"[(,]method[,)]", marker) for marker in attrs):
        parameters = node.child_by_field_name("parameters")
        receiver = next(child for child in parameters.named_children if child.type == "parameter")
        target = receiver.child_by_field_name("type")
        if target.type == "reference_type":
            target = target.child_by_field_name("type")
        owner += "::" + text(target)
    return owner, ((attr.start_point.row + 1, attr.end_point.row + 1),)


def signature_of(data, decl, start, role):
    """Keep macro matchers and tuple types, leaving child contracts on their own articles."""
    if role == "macro":
        name = decl.child_by_field_name("name")
        rules = [text(rule.child_by_field_name("left")) + " => …" for rule in decl.named_children
                 if rule.type == "macro_rule"]
        return data[start.start_byte:name.end_byte].decode() + " { " + "; ".join(rules) + " }"
    body = decl.child_by_field_name("body")
    if decl.type == "macro_invocation":
        body = decl
    elif not body or (role != "variant" and body.type != "ordered_field_declaration_list"):
        end = body.start_byte if body else decl.end_byte
        return data[start.start_byte:end].decode().strip()
    pieces, cursor = [], start.start_byte
    for comment in nodes("rust", body, "line_comment block_comment"):
        if not comment.text.startswith((b"///", b"/**")):
            continue
        line = data.rfind(b"\n", 0, comment.start_byte) + 1
        standalone = line >= cursor and not data[line:comment.start_byte].strip()
        if standalone:
            pieces.append(data[cursor:line])
        else:
            pieces.append(data[cursor:comment.start_byte] + b" ")
        cursor = comment.end_byte
        # Rust includes the newline in a doc comment but ordinary //// input
        # can leave it outside the token. Remove exactly the documented line.
        if (standalone and comment.type == "line_comment"
                and not comment.text.endswith(b"\n") and data[cursor:cursor + 1] == b"\n"):
            cursor += 1
    pieces.append(data[cursor:decl.end_byte])
    return b"".join(pieces).decode().strip()


def declarations(file, data, language):
    """Enumerate syntax even where the selected target has no individual compiler item."""
    lines = data.decode().splitlines()
    root = rust_tree(file, data)
    definitions = {text(n.child_by_field_name("name")): n for n in nodes("rust", root, "macro_definition")
                   if re.search(rb"\b(?:enum|impl|fn)\b", macro_code(n))}
    stack = [(root, file, {"host", "wasm"}, "")]

    def entry(decl, ident, role, scope, reason, access, name=None, start=None, expansion=()):
        """Use identifier coordinates for matching and declaration coordinates for display."""
        start = start or decl
        signature = signature_of(data, decl, start, role)
        line, column = start.start_point
        name_line, name_column = ident.start_point
        attr = start
        while attr.prev_named_sibling and attr.prev_named_sibling.type == "attribute_item":
            attr = attr.prev_named_sibling
        docs = docs_before(lines, attr.start_point.row + 1) if not lines[line].encode()[:column].strip() else ""
        path = next((a[8:-2] for a in attrs if a.startswith('#[path="')), "")
        inputs = decl.child_by_field_name("parameters") if role == "function" else None
        output = decl.child_by_field_name("return_type") if role == "function" else None
        formals = tuple({"name": text(arg.child_by_field_name("pattern")) if arg.child_by_field_name("pattern") else "",
                         "syntax": text(arg)} for arg in inputs.named_children
                        if arg.type.endswith("parameter")) if inputs else ()
        return RustDeclaration(file, line + 1, name or text(ident), role, signature, scope, docs,
                               access, name_line + 1, reason, column + 1,
                               len(lines[name_line].encode()[:name_column].decode()) + 1,
                               tuple(sorted(targets)), expansion, path, formals, text(output) if output else "")

    while stack:
        node, owner, targets, lexical = stack.pop()
        kind = node.type
        attrs = tuple(attributes(node))
        targets = active(attrs, targets)
        if not targets or kind in {"attribute_item", "token_tree", "line_comment",
                                    "block_comment", "parameters", "macro_rule"}:
            continue
        if kind == "block":
            lexical = lexical or "block-local item"
        if kind == "foreign_mod_item" and any("wasm_bindgen" in a for a in attrs):
            lexical = "wasm-bindgen input"
        if kind == "macro_invocation":
            yield from macro_sites(file, data, definitions, node, owner, entry)
            continue
        if kind == "ordered_field_declaration_list":
            fields = node.children_by_field_name("type")
            if not fields and node.named_child_count:
                raise ValueError(f"{file}:{node.start_point.row+1}: unclassified tuple fields")
            for position, field in enumerate(fields):
                prev = field.prev_named_sibling
                start = prev if prev and prev.type == "visibility_modifier" else field
                if active(attributes(start), targets):
                    yield entry(field, field, "struct_field", owner, lexical,
                                "public" if text(start) == "pub" else "private", str(position), start)
            continue
        name = node.child_by_field_name("name")
        body = node.child_by_field_name("body")
        if kind == "mod_item" and not production(Path(text(name) + ".rs")):
            continue
        if kind == "impl_item":
            owner += "::" + data[node.start_byte:body.start_byte].decode().strip()
        if kind in ROLES:
            access = visibility(node)
            if kind == "use_declaration":
                if access != "private":
                    for source, alias in use_names(node.child_by_field_name("argument")):
                        yield entry(node, source, "use", owner, lexical, access, alias)
                continue
            if not name:
                raise ValueError(f"{file}:{node.start_point.row+1}: unnamed {kind}")
            if text(name) == "_":
                continue
            origin = "module declaration" if kind == "mod_item" and not body else lexical
            role = ROLES[kind]
            expansion = ()
            if lexical == "wasm-bindgen input":
                # The generated transparent struct and inherent methods have
                # one compiler span, while their source declarations differ.
                owner, expansion = binding_site(node, attrs, owner)
                if kind == "associated_type":
                    role = "struct"
                origin = ""
            if node.parent.type == "declaration_list" and node.parent.parent.type in {"impl_item", "trait_item"}:
                role = {"constant": "assoc_const", "type_alias": "assoc_type"}.get(role, role)
            yield entry(node, name, role, owner, origin, access, expansion=expansion)
            owner += "::" + text(name)
        stack.extend((child, owner, targets, lexical) for child in reversed(node.named_children))


def crates():
    """Document the production targets separately so binary and library JSON cannot collide."""
    workspace = Path("src/frontend/iced/Cargo.toml")
    iced = workspace.parent
    host, wasm = "x86_64-unknown-linux-gnu", "wasm32-unknown-unknown"
    yield workspace, "mmltk-browser-app", "--lib", wasm, iced / "src/lib.rs"
    yield workspace, "mmltk-browser-app", "--bin", wasm, iced / "src/main.rs"
    yield workspace, "mmltk-studio-compiler", "--bin", host, iced / "studio-compiler/src/main.rs"
    yield workspace, "mmltk-phone", "--lib", host, Path("src/backend/media/phone/src/lib.rs")
    site = Path("tools/docs/site/Cargo.toml")
    if site.is_file():
        yield site, "mmltk-docs-site", "--bin", host, site.parent / "src/main.rs"


def evidence_path(package, kind):
    """Separate the browser executable and library even when the crate names coincide."""
    return OUTPUT / "rustdoc/evidence" / f"{package}-{kind[2:]}.json"


def generate():
    """Retain one complete private and hidden compiler report per selected target."""
    for key in ("MMLTK_APPLICATION_BINDINGS_PATH", "MMLTK_STUDIO_PATH"):
        if not Path(os.environ.get(key, "")).is_file():
            raise ValueError(f"missing CMake-generated {key}")
    target_dir = OUTPUT / "rustdoc"
    for manifest, package, kind, target, _ in crates():
        command = ["cargo", "+nightly-2026-11-10", "rustdoc", "--locked",
                   "--manifest-path", str(manifest), "--target-dir", str(target_dir),
                   "--package", package, "--target", target, kind]
        if kind == "--bin":
            command.append(package)
        command += ["--", "-Z", "unstable-options", "--output-format", "json",
                    "--document-private-items", "--document-hidden-items"]
        path = target_dir / target / "doc" / (package.replace("-", "_") + ".json")
        path.unlink(missing_ok=True)
        subprocess.run(command, check=True)
        evidence = evidence_path(package, kind)
        evidence.parent.mkdir(parents=True, exist_ok=True)
        path.replace(evidence)


def owners(index):
    """Retain parent IDs, tuple positions and proven local names for canonical receivers."""
    parents, positions, aliases = {}, {}, defaultdict(set)
    for key, item in index.items():
        if item["crate_id"]:
            continue
        role, value = next(iter(item["inner"].items()))
        if role == "use" and value["id"] is not None and not value["is_glob"]:
            aliases[value["id"]].add(value["name"])
        if role == "type_alias" and "resolved_path" in value["type"]:
            aliases[value["type"]["resolved_path"]["id"]].add(item["name"])
        if role not in {"module", "struct", "union", "enum", "variant", "impl", "trait"}:
            continue
        kind = value.get("kind")
        if isinstance(kind, dict):
            tag, detail = next(iter(kind.items()))
            if tag == "tuple":
                for position, child in enumerate(detail):
                    if child is not None:
                        positions[str(child)] = str(position)
                        parents[str(child)] = key
            elif isinstance(detail, dict):
                for child in detail.get("fields", []):
                    parents[str(child)] = key
        for field in ("items", "fields", "variants"):
            for child in value.get(field, []):
                parents[str(child)] = key
    return parents, positions, aliases


def public_paths(index, root):
    """Follow public module children and re-exports from this crate's root."""
    reachable, pending = set(), [str(root)]
    while pending:
        key = pending.pop()
        if key in reachable:
            continue
        reachable.add(key)
        inner = index[key]["inner"]
        edge = inner.get("use")
        if edge:
            target = str(edge["id"])
            if target not in index or index[target]["crate_id"]:
                continue
            if not edge["is_glob"]:
                pending.append(target)
                continue
            # A glob exposes the contents without exposing the enclosing name.
            inner = index[target]["inner"]
            if "enum" in inner:
                pending.extend(map(str, inner["enum"]["variants"]))
        if "module" in inner:
            for child in inner["module"]["items"]:
                if index[str(child)]["visibility"] == "public":
                    pending.append(str(child))
    return reachable


def access_of(index, parents, reachable, key):
    """Preserve private inherent members and limit public paths through type and trait owners."""
    if key in reachable:
        return "public"
    item = index[key]
    parent = index.get(parents.get(key))
    relation = next(iter(parent["inner"])) if parent else ""
    impl = parent["inner"]["impl"] if relation == "impl" else None
    inherited = relation in {"variant", "trait"} or "variant" in item["inner"] or impl and impl["trait"]
    if not inherited and item["visibility"] != "public":
        # A private item and an explicit pub(self) can both appear as
        # restricted to this module. Resolve the distinction at the source.
        return "private" if item["visibility"] == "default" else None
    if impl:
        through = [impl["for"].get("resolved_path"), impl["trait"]]
        owners = [str(path["id"]) for path in through if path and str(path["id"]) in index]
    elif parent:
        owners = [parents[key]]
    else:
        owners = []
    for owner in owners:
        if not index[owner]["crate_id"] and access_of(index, parents, reachable, owner) != "public":
            return "internal"
    return "public"


def module_source(decl):
    """Resolve an external mod from its actual declaring file and enclosing inline modules."""
    source = Path(decl.file)
    inline = decl.owner.split("::")[1:]
    if decl.module_path:
        target = source.parent.joinpath(*inline, decl.module_path)
    else:
        base = source.parent if source.stem in {"lib", "main", "mod"} else source.with_suffix("")
        base = base.joinpath(*inline)
        paths = [base / f"{decl.name}.rs", base / decl.name / "mod.rs"]
        found = [path for path in paths if path.is_file()]
        if len(found) != 1:
            raise ValueError(f"{decl.key}: expected one Rust module, found {found}")
        target, = found
    return str(target.resolve().relative_to(Path.cwd()))


def included_sources(manifest):
    """Follow the handwritten source included by the generated Studio module."""
    for variable in ("MMLTK_STUDIO_PATH", "MMLTK_APPLICATION_BINDINGS_PATH"):
        source = Path(os.environ[variable]).read_bytes()
        for match in re.finditer(rb'include!\(\s*concat!\(\s*env!\("CARGO_MANIFEST_DIR"\),\s*"(/[^"]+\.rs)"',
                                 source):
            yield str(manifest.parent / match[1].decode().lstrip("/"))


def memberships(declarations, files):
    """Compute each target's reachable modules and binding sites independently of rustdoc."""
    modules, targets, children = defaultdict(list), defaultdict(set), defaultdict(list)
    for decl in declarations:
        if decl.lexical_origin == "module declaration":
            modules[decl.file].append(decl)
    for manifest, package, kind, triple, root in crates():
        report = evidence_path(package, kind).name
        architecture = "wasm" if triple.startswith("wasm") else "host"
        pending = [str(root)]
        if package == "mmltk-browser-app" and kind == "--lib":
            pending.extend(included_sources(manifest))
        reached = set()
        while pending:
            file = pending.pop()
            if file in reached:
                continue
            if file not in files:
                raise ValueError(f"{report}: untracked Rust module {file}")
            targets[file, architecture].add(report)
            reached.add(file)
            for decl in modules[file]:
                if architecture not in decl.targets:
                    continue
                child = module_source(decl)
                if production(Path(child)):
                    pending.append(child)
                    children[report, child, decl.name].append(decl)
                else:
                    decl.lexical_origin = "external module"
    for file in files:
        if not targets[file, "host"] and not targets[file, "wasm"]:
            raise ValueError(f"{file}: no production Rust module owner")
    return targets, children


def compiler_items(files, errors):
    """Classify every local named record before joining by role, owner and identifier."""
    generated = {Path(os.environ[key]).resolve() for key in
                 ("MMLTK_APPLICATION_BINDINGS_PATH", "MMLTK_STUDIO_PATH")}
    for manifest, package, kind, _, root in crates():
        path = evidence_path(package, kind)
        report = json.loads(path.read_bytes())
        index = report["index"]
        if not report["includes_private"] or not index or str(report["root"]) not in index:
            raise ValueError(f"{path}: missing private rustdoc corpus")
        roots = [Path.cwd(), root.parent.parent, manifest.parent]
        parents, positions, aliases = owners(index)
        reachable = public_paths(index, report["root"])
        count = 0
        for key, item in index.items():
            if item["crate_id"] or key == str(report["root"]):
                continue
            role, value = next(iter(item["inner"].items()))
            span = item["span"]
            if role == "impl" or not span:
                continue
            name = positions.get(key, item["name"])
            if role == "use":
                name = value["name"]
            if not name or name == "_":
                continue
            locations = [(base / span["filename"]).resolve() for base in roots]
            if any(location in generated for location in locations):
                continue
            local = [location.relative_to(Path.cwd()) for location in locations
                     if location.is_relative_to(Path.cwd()) and location.is_file()]
            if local and not production(local[0]):
                continue
            file = next((str(candidate) for candidate in local if str(candidate) in files), None)
            if not file:
                errors.append(f"{path.name}:{key}: unclassified Rust source {span['filename']}")
                continue
            target = None
            if role == "use":
                start, end = tuple(span["begin"]), tuple(span["end"])
                if any(a <= start and end <= b for a, b in private_imports(file).get(start[0], ())):
                    continue
                if value["id"] is not None:
                    target = str(value["id"])
            if role == "constant" and value["type"].get("resolved_path", {}).get("path") == "$crate::thread::LocalKey":
                role = "static"
            parent = index.get(parents.get(key))
            receiver_id = None
            owner = set()
            if parent:
                parent_role, payload = next(iter(parent["inner"].items()))
                derived = "automatically_derived" in parent["attrs"]
                if derived and parent_role == "struct" and role == "struct_field":
                    continue  # Storage for a generated transparent bridge type.
                if parent_role == "impl":
                    if (payload["is_synthetic"] or payload["blanket_impl"] is not None
                            or derived and payload["trait"]):
                        continue
                    receiver = payload["for"]
                    resolved = receiver.get("resolved_path", {})
                    receiver_id = resolved.get("id")
                    canonical = receiver.get("primitive") or resolved.get("path", "").split("::")[-1]
                    if canonical:
                        owner.add(canonical)
                        owner.update(aliases.get(resolved.get("id"), ()))
                elif parent_role != "module" and parent["name"]:
                    owner.add(parent["name"])
                    receiver_id = parents[key]
            count += 1
            yield (path.name, key, file, name, role, owner, span,
                   access_of(index, parents, reachable, key), item["docs"], target, receiver_id)
        if not count:
            raise ValueError(f"{path}: no tracked Rust declarations")


def corresponds(decl, start, end, owner):
    """Match the identifier or its expansion at a proven owner and invocation."""
    if owner and owner.isdisjoint(re.findall(r"\w+", decl.owner.removeprefix(decl.file))):
        return False
    if start <= (decl.name_line, decl.name_column) <= end:
        return True
    return any(first <= start[0] <= last and end[0] <= last for first, last in decl.expansion)


def reconcile(declarations, files, errors):
    """Pair each declaration with its contract and unique evidence from every required target."""
    targets, modules = memberships(declarations, files)
    expected, required = defaultdict(list), {}
    for decl in declarations:
        reports = set().union(*(targets[decl.file, target] for target in decl.targets))
        required[id(decl)] = reports
        if not reports:
            decl.lexical_origin = "target alternative"
        elif decl.lexical_origin == "module declaration":
            decl.lexical_origin = ""
        for report in reports:
            expected[report, decl.file, decl.kind, decl.name.removeprefix("r#")].append(decl)
    matched, comments, imports = defaultdict(dict), defaultdict(set), defaultdict(list)
    receivers = defaultdict(list)
    for report, key, file, name, role, owner, span, access, docs, target, receiver in compiler_items(files, errors):
        start, end = tuple(span["begin"]), tuple(span["end"])
        candidates = [decl for decl in expected[report, file, role, name]
                      if corresponds(decl, start, end, owner)]
        if role == "module" and not candidates:
            candidates = modules[report, file, name]
        if len(candidates) != 1:
            errors.append(f"{report}:{key}: {file}:{start[0]}:{name}: "
                          f"{len(candidates)} source matches for {role} under {sorted(owner)}")
            continue
        decl = candidates[0]
        previous = matched[id(decl)]
        if report in previous:
            errors.append(f"{decl.key}: ambiguous compiler items {previous[report]} and {key}")
            continue
        if access is None:
            access = "private" if decl.access == "private" else "internal"
        previous[report] = {"id": key, "access": access}
        if target is not None:
            imports[report, target].append(id(decl))
        if receiver is not None:
            receivers[report, str(receiver)].append(id(decl))
        if docs:
            comments[id(decl)].add(docs)
    links = defaultdict(set)
    owners_by_decl = defaultdict(set)
    for decl in declarations:
        # Only target another authored declaration in this corpus. An import
        # can also name a generated binding or a dependency with no article.
        for report, match in matched.get(id(decl), {}).items():
            for importer in imports.get((report, match["id"]), ()):
                links[importer].add(decl.symbol("Rust")["id"])
            for member in receivers.get((report, match["id"]), ()):
                owners_by_decl[member].add(decl.symbol("Rust")["id"])
    for decl in declarations:
        evidence = matched.get(id(decl), {})
        if not decl.lexical_origin:
            for report in sorted(required[id(decl)] - evidence.keys()):
                errors.append(f"{decl.key}: missing {decl.kind} rustdoc span in {report}")
        if evidence:
            # Retain every target's visibility and expose the most widely
            # reachable path as the single summary used by the API renderer.
            levels = {entry["access"] for entry in evidence.values()}
            decl.access = next(value for value in ("public", "internal", "private") if value in levels)
        prose = comments.get(id(decl), set())
        if len(prose) > 1:
            errors.append(f"{decl.key}: conflicting documentation across targets")
        elif prose:
            decl.docs, = prose
        symbol = decl.symbol("Rust")
        if len(owners_by_decl[id(decl)]) == 1:
            symbol["parent_id"], = owners_by_decl[id(decl)]
        if decl.formals:
            symbol["formals"] = list(decl.formals)
        if decl.result_type:
            symbol["result_type"] = decl.result_type
        symbol["rustdoc"] = evidence
        if not evidence:
            symbol["lexical_origin"] = decl.lexical_origin
        if id(decl) in links:
            symbol["links"] = sorted(links[id(decl)])
        yield decl, symbol


def records(files, errors):
    """Join compiler facts onto real source spelling and expose origin IDs for independent checks."""
    generate()
    items = [item for file in files for item in declarations(file, Path(file).read_bytes(), "Rust")]
    for _, symbol in reconcile(items, set(files), errors):
        yield symbol
