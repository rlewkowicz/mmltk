"""Inventory native syntax without consulting symbols or compiler callbacks."""

from hashlib import sha256
from pathlib import Path
import json
import os
import re

from project import (LEXICAL, linkage_scope, namespace_contract, namespace_path, prose, same_tag,
                     owner_rank, template_key, written_name)
from sources import (
    NativeDeclaration, DMA, NON_CMAKE, OUTPUT, docs_before, forward_tag, load_json, materializations, materialized_kind,
    materialized_name, native_identifier, nodes, parser, production, signature_start, syntax_input, text,
)


def registrations(files):
    """Reconcile standalone and product translation units against both CMake graphs."""
    compiled = set()
    graphs = os.environ.get("MMLTK_DOCS_GRAPHS", ".cache/cmake/release:.cache/cmake/tools")
    for graph in (*graphs.split(":"), os.environ.get("MMLTK_DOCS_DEV_GRAPH")):
        if not graph:
            continue
        commands = Path(graph) / "compile_commands.json"
        if not commands.is_file():
            yield f"{commands}: missing compiler inventory"
            continue
        for command in load_json(commands):
            path = (Path(command["directory"]) / command["file"]).resolve()
            if not path.is_relative_to(Path.cwd()):
                continue
            relative = path.relative_to(Path.cwd())
            isolated = re.search(r"/header-isolation/[^/]+/(src/.+)\.cpp$", str(path))
            if isolated:
                relative = Path(isolated[1])
                header = relative.relative_to("src")
                if not path.is_file() or path.read_text().strip() != f'#include "{header}"':
                    yield f"{relative}: missing or stale CMake isolation input {path}"
            if relative.parts[0] in {"src", "tools"} and production(relative):
                compiled.add(str(relative))
    units = {name for name in files if Path(name).suffix in {
        ".cpp", ".cppm", ".c", ".cc", ".cxx", ".ixx", ".cu"
    } and not name.startswith(DMA)}
    # The diagnostic wrapper compiles arbitrary program paths. Its example is
    # tracked, but has no CMake target. Keep declaration checks for it.
    units.discard(str(NON_CMAKE["diagnostic"]))
    plugin = str(NON_CMAKE["plugin"])
    if plugin in units and plugin in Path("docker/Dockerfile.docs").read_text():
        units.remove(plugin)
    for name in sorted(units - compiled):
        yield f"{name}: missing CMake registration"
    for name in sorted(compiled - files.keys()):
        yield f"{name}: untracked CMake source"


## Both definitions and standalone forward declarations introduce tag names.
TAGS = {"struct_specifier", "class_specifier", "enum_specifier", "union_specifier"}
## A named module has a provider or partition declaration, unlike a global module fragment.
MODULE_DECLARATION = re.compile(rb"(?m)^[ \t]*((?:export\s+)?module\s+([\w.:]+)\s*;)")


def written(data, item, kind, label):
    """Recover the authored owner on out-of-line and specialized declarators."""
    if kind not in {"declaration", "field_declaration", "function_definition"} | TAGS:
        return label
    return written_name(data, item, label)


def source_access(data, node):
    """Read member access and module exports from the original source."""
    if node.type == "namespace_definition":
        return "internal"
    offset = node.start_byte
    while node:
        if node.type == "field_declaration_list":
            for sibling in reversed(node.named_children):
                if sibling.type == "access_specifier" and sibling.end_byte <= offset:
                    return text(sibling)
            return "private" if node.parent.type == "class_specifier" else "public"
        if node.type in {"namespace_definition", "compound_statement"}:
            start = data.rfind(b"\n", 0, node.start_byte) + 1
            if data[start:node.start_byte].strip() == b"export":
                return "public"
            if node.type == "compound_statement":
                return "internal"
        node = node.parent
    return "internal"


def local_items(body, language):
    """Retain block-local types, aliases, using declarations and macros, excluding data locals."""
    grammar = "c" if language == "C" else "cpp"
    kinds = "type_definition struct_specifier enum_specifier union_specifier preproc_def preproc_function_def"
    if grammar == "cpp":
        kinds += " class_specifier alias_declaration using_declaration namespace_alias_definition"
    for node in nodes(grammar, body, kinds):
        if node.type in TAGS and not node.child_by_field_name("body") and not forward_tag(node):
            continue
        ancestor = node.parent
        while ancestor and ancestor != body:
            if ancestor.type in TAGS or ancestor.type in {"type_definition", "alias_declaration"}:
                break
            ancestor = ancestor.parent
        if ancestor == body:
            yield node


def non_declaration(node):
    """Recognize grammar gaps that leave named declarations and their source ranges intact."""
    if not node.parent:
        return False
    context = node.parent.type
    if context == "optional_parameter_declaration" and node.text == b"*":
        return True  # Unnamed pointer with a default value.
    if context == "template_parameter_list" and re.fullmatch(rb"\*|= \w+", node.text):
        return True  # Default template type or constrained parameter.
    if context == "template_instantiation" and node.is_missing:
        return True  # Explicit instantiation introduces no new declaration.
    if context in {"template_argument_list", "pointer_type_declarator"} and b"::*" in node.parent.text:
        return True  # Pointer-to-member argument of a specialization.
    if node.is_missing and context in {"compound_literal_expression", "delete_expression"}:
        return True  # Anonymous brace initializer or deleted free function.
    # Function expressions and ordinary local data have no declarations of
    # their own. Keep recovery in nested types and aliases blocking.
    if re.search(rb"\b(?:struct|union|class|typedef|using|enum|namespace)\b|#define", node.text):
        return False
    parent = node.parent
    while parent:
        if parent.type in TAGS or parent.type in {"type_definition", "alias_declaration", "using_declaration"}:
            return False
        if parent.type == "compound_statement" and parent.parent.type in {"function_definition", "lambda_expression"}:
            return True
        if parent.type == "function_definition":
            return False
        parent = parent.parent
    return False


def recovery(file, root, errors, diagnostics):
    """Diagnose each syntax recovery independently of the declaration traversal."""
    pending = [root] if root.has_error else []
    while pending:
        node = pending.pop()
        if node.is_error or node.is_missing:
            detail = f"missing {node.type}" if node.is_missing else text(node)[:100].strip()
            issues = diagnostics if non_declaration(node) else errors
            issues.append(f"{file}:{node.start_point.row+1}: native syntax in "
                          f"{node.parent.type if node.parent else 'file'}: {detail}")
        pending.extend(c for c in node.children if c.has_error)


def declarations(file, data, language, errors, diagnostics):
    """Walk lexical owners and preserve authored sites before consulting either compiler."""
    lines = data.decode().splitlines()

    def site(offset, line, label, kind, signature, owner, qualified, definition,
             name_line=0, leading=True, access="internal"):
        """Credit a leading comment only to the first declarator starting on that line."""
        column = offset - data.rfind(b"\n", 0, offset)
        docs = ""
        if not file.startswith(DMA) and leading and not lines[line - 1].encode()[:column - 1].strip():
            docs = docs_before(lines, line)
        return NativeDeclaration(file, line, label, kind, signature, owner, docs, access, name_line,
                                 column=column, qualified=qualified, definition=definition)

    for match in MODULE_DECLARATION.finditer(data):
        if match[1].startswith(b"export") or b":" in match[2]:
            label = match[2].decode()
            yield site(match.start(1), data.count(b"\n", 0, match.start()) + 1,
                       label, "module", match[1].decode(), file, label, True,
                       access="public" if match[1].startswith(b"export") else "internal")
    masked = syntax_input(data)
    root = parser("c" if language == "C" else "cpp").parse(masked).root_node
    recovery(file, root, errors, diagnostics)
    for match in materializations(data):
        start = match.start()
        name = materialized_name(match)
        label_byte = match.start(2) + len(match[2]) - len(match[2].lstrip())
        yield site(start, data.count(b"\n", 0, start) + 1, name, materialized_kind(match),
                   match[0].decode().strip(), file, "", match[1] != b"MMLTK_RASTER_CUDA_LAUNCHER",
                   data.count(b"\n", 0, label_byte) + 1)
    stack = [(root, file, None)]
    while stack:
        node, owner, template = stack.pop()
        kind = node.type
        name = node.child_by_field_name("name")
        body = node.child_by_field_name("body")
        children, names = [], []
        if kind in {"translation_unit", "declaration_list", "field_declaration_list",
                    "enumerator_list", "linkage_specification", "friend_declaration",
                    "template_declaration", "ERROR"} or kind.startswith(("preproc_if", "preproc_el")):
            if kind in {"template_declaration", "friend_declaration"}:
                template = template or node
            if kind == "friend_declaration":
                # An inline friend belongs to the enclosing namespace.
                parent = node.parent
                while parent and parent.type != "namespace_definition":
                    if parent.type in TAGS and parent.child_by_field_name("name"):
                        owner = owner.rsplit("::", 1)[0]
                    parent = parent.parent
            children = node.named_children
        elif kind == "compound_statement":
            # export blocks are declaration scopes. Macro-defined routines
            # carry ordinary blocks after their invocation has been projected.
            before = data[max(0, node.start_byte-100):node.start_byte]
            children = (node.named_children if re.search(rb"\bexport\s*$", before)
                        else list(local_items(node, language)))
        elif kind in TAGS or kind == "namespace_definition":
            if name and (body or forward_tag(node)):
                names.append(name)
            if body:
                children = [body]
                if not name and kind == "namespace_definition":
                    owner += "::(anonymous namespace)"
        elif kind in {"declaration", "field_declaration", "function_definition", "type_definition"}:
            if kind == "declaration" and node.parent.type == "friend_declaration":
                # The class grants access to a nonmember. An inline friend
                # definition still owns a function and passes through below.
                continue
            base = node.child_by_field_name("type")
            if base and (base.child_by_field_name("body") or base.type in TAGS and forward_tag(base)):
                children = [base]
            names = node.children_by_field_name("declarator")
            if not names and not children:
                errors.append(f"{file}:{node.start_point.row+1}: unclassified {kind}")
            if body:
                children.extend(local_items(body, language))
                if (kind == "function_definition"
                        and re.match(rb"TORCH_LIBRARY_(?:IMPL|FRAGMENT)\s*\(", node.text)):
                    # Torch's registration block has no authored function name.
                    # Keep declarations local to the registration body.
                    names = []
            elif not children and kind != "type_definition" and b"{" in node.text:
                # A global or field initializer can contain a lambda with
                # handwritten local types even though its parent has no body.
                children.extend(local_items(node, language))
        elif kind == "static_assert_declaration":
            children = list(local_items(node, language))
        elif kind in {"alias_declaration", "concept_definition", "enumerator",
                      "namespace_alias_definition", "preproc_def", "preproc_function_def"}:
            if name:
                names.append(name)
            if kind == "alias_declaration":
                children = [tag for tag in nodes("cpp", node, "struct_specifier class_specifier union_specifier")
                            if forward_tag(tag)]
        elif kind == "using_declaration" and node.named_children:
            names.append(node.named_children[-1])
        elif kind == "expression_statement":
            # At file or class scope a standalone macro call can introduce
            # declarations. Kernel metadata and Torch registration refer only
            # to existing names or generate anonymous implementation glue.
            invocation = re.match(rb"([A-Z][A-Z_0-9]+)\s*\(", node.text)
            if invocation and not invocation[1].startswith((b"TORCH_LIBRARY_", b"MODULE_")):
                errors.append(f"{file}:{node.start_point.row+1}: unclassified macro {invocation[1].decode()}")
        elif kind.endswith(("_declaration", "_definition")) and kind != "attribute_declaration":
            errors.append(f"{file}:{node.start_point.row+1}: unclassified native declaration {kind}")
        scope = ""
        for item in names:
            start = template or node
            end = body.start_byte if body else node.end_byte
            label = text(item) if kind == "namespace_definition" else native_identifier(item)
            if not label:
                errors.append(f"{file}:{item.start_point.row+1}: missing identifier in {kind}")
                continue
            offset = signature_start(data, masked, start)
            line = start.start_point.row + 1 - data.count(b"\n", offset, start.start_byte)
            scope = namespace_path(item) if kind == "namespace_definition" else written(data, item, kind, label)
            qualified = (owner + "::" + scope).removeprefix(file + "::")
            if kind in {"preproc_def", "preproc_function_def"}:
                qualified = label
            access = "internal" if file.startswith(DMA) else source_access(data, node)
            yield site(offset, line, label, kind, data[offset:end].decode().strip(), owner, qualified,
                       bool(body and kind != "namespace_definition"), item.start_point.row + 1,
                       item == names[0], access)
        if scope and children and body:
            if kind == "function_definition" and not file.startswith(DMA):
                scope += "()"
            owner += "::" + scope
        stack.extend((child, owner, template if kind in {"template_declaration", "friend_declaration"} else None)
                     for child in reversed(children))


def supported(item, role):
    """Allow the compiler to resolve ambiguous data, member and function declarators."""
    if item.kind == "declaration":
        return role in {"variable", "function"}
    if item.kind == "field_declaration":
        return role == "function" or role == (
            "variable" if re.search(r"\bstatic\b", item.signature) else "field")
    if item.kind == "function_definition":
        return role == "function"
    if item.kind == "concept_definition":
        return role == "concept"
    return role == LEXICAL.get(item.kind, item.kind)


def lexical(item, role):
    """Permit only independently identifiable source-only sites."""
    if role == "function":
        # connected() also requires the exact compiler-observed definition.
        return (item.kind == "declaration" and not item.definition
                and bool(re.match(r"template\s*<", item.signature)))
    if role in {"record", "field"} and item.file.endswith(".c"):
        return item.kind in {"struct_specifier", "union_specifier", "field_declaration"}
    if role == "variable" and item.kind == "declaration":
        return bool(re.search(r"\btemplate\s*<", item.signature)
                    and re.search(r"\b" + re.escape(item.name) + r"\s*<[^;]+>\s*=", item.signature)
                    and item.qualified.endswith(">"))
    if role in {"module", "namespace", "using", "namespace-alias", "typedef"}:
        return True
    if role in {"record", "enum"} and not item.definition:
        return True
    if role in {"enum", "enum-constant"}:
        return "()::" in item.qualified or bool(MODULE_DECLARATION.search(Path(item.file).read_bytes()))
    if role == "macro":
        # A compiler may observe only one of several conditional directives.
        depth = 0
        with Path(item.file).open() as stream:
            for number, line in enumerate(stream, 1):
                if number == item.line:
                    break
                depth += bool(re.match(r"\s*#\s*if(?:n?def)?\b", line))
                depth -= bool(re.match(r"\s*#\s*endif\b", line))
        return depth > 0
    return False


def contains(item, location):
    """Check the compiler's one-based UTF-8 position against the original source span."""
    if location["file"] != item.file:
        return False
    lines = item.signature.split("\n")
    offset = location["line"] - item.line
    if not 0 <= offset < len(lines):
        return False
    first = 1 if offset else item.column
    return first <= location["column"] <= first + len(lines[offset].encode())


def connected(origins):
    """Require one scope for reopenings and tags, or co-observed compiler identities."""
    if len(origins) == 1:
        return origins[0]["kind"] != "function" or bool(origins[0]["evidence"])
    role = origins[0]["kind"]
    if role in {"macro", "module"} or any(origin["kind"] != role for origin in origins):
        return False
    definitions = [origin for origin in origins if origin["definition"]]
    if len(definitions) > 1:
        return False
    if role == "namespace" or (not definitions and role in {"record", "enum"}):
        return len({linkage_scope(origin) for origin in origins}) == 1
    if definitions and role in {"record", "enum"}:
        return all(same_tag(origin, definitions[0]) for origin in origins)
    if role == "function" and any(not origin["evidence"] for origin in origins):
        if len(definitions) != 1 or not definitions[0]["evidence"]:
            return False
        key = template_key(definitions[0])
        if not key or any(template_key(origin) != key for origin in origins if not origin["evidence"]):
            return False
        origins = [origin for origin in origins if origin["evidence"]]
    components = []
    for origin in origins:
        evidence = set(origin["evidence"])
        for component in components.copy():
            if component & evidence:
                evidence.update(component)
                components.remove(component)
        components.append(evidence)
    return len(components) == 1


class Evidence:
    """Bind every native origin to an accepted source and its compiler evidence."""

    def __init__(self, files):
        """Read the compiler corpus independently of the projected JSON Lines records."""
        self.files, self.corpus, self.claimed = files, {}, {}
        self.namespaces = set()
        if load_json(OUTPUT / "native/unresolved.json") != []:
            raise ValueError("unresolved compiler sites in native/unresolved.json")
        self.accepted = set(load_json(OUTPUT / "native/accepted.json"))
        for entry in load_json(OUTPUT / "native/corpus.json"):
            key = entry["compiler"] + "-" + entry["id"]
            if key in self.corpus:
                raise ValueError(f"duplicate compiler identity {key}")
            self.corpus[key] = entry
        if {entry["compiler"] for entry in self.corpus.values()} != {"gcc", "clang"}:
            raise ValueError("incomplete native corpus")

    def observe(self, item, origin):
        """Replay each claimed compiler identity at one authored declaration."""
        role, keys = origin["kind"], origin["evidence"]
        if not isinstance(keys, list) or keys != sorted(set(keys)):
            raise ValueError(f"{item.key}: duplicate or malformed evidence")
        if not keys:
            if not origin.get("lexical_origin") or not lexical(item, role) or item.file not in self.accepted:
                raise ValueError(f"{item.key}: unsupported source-only origin")
            if origin["access"] != item.access:
                raise ValueError(f"{item.key}: stale lexical visibility")
            return
        if "lexical_origin" in origin:
            raise ValueError(f"{item.key}: conflicting lexical and compiler evidence")
        for key in keys:
            raw = self.corpus[key]
            if raw["kind"] != role and not (role == "field" and raw["kind"] == "variable"):
                raise ValueError(f"{item.key}: compiler role mismatch")
            if not any(contains(item, loc) for loc in raw["origins"]):
                raise ValueError(f"{item.key}: missing compiler position for {key}")
            name = re.sub(r"@[\w.]+", "", raw["name"])
            if (role != "using" and name != (item.qualified.split("::")[-1] if role == "namespace" else item.name)
                    and not (role == "function" and (name.startswith(item.name + "<")
                                                     or item.name.startswith("operator")))):
                raise ValueError(f"{item.key}: compiler spelling mismatch")
            # GCC reports linkage for a namespace and its enumerators while
            # Clang can report member access. Check the source in both cases.
            access = (item.access if role in {"namespace", "enum-constant"} or raw["access"] in {"", "none"}
                      else raw["access"])
            if origin["access"] != access or not item.qualified and origin["qualified"] != raw["qualified"]:
                raise ValueError(f"{item.key}: compiler access or expansion owner mismatch")

    def check(self, record, expected):
        """Check spelling, identity, ownership and the selected declaration's actual prose."""
        origins = record["origins"]
        if not origins or not connected(origins):
            raise ValueError("unrelated native origins")
        namespace = record["kind"] == "namespace"
        fields = "file line name language qualified signature access".split()
        if namespace:
            fields.append("column")
        sites, primary = [], []
        for origin in origins:
            file = origin["file"]
            if file.startswith(DMA) or self.files.get(file) not in {"C", "C++", "CUDA"}:
                raise ValueError(f"invalid native source {file}")
            candidates = [d for d in expected.get((file, origin["line"], origin["name"]), [])
                          if d.column == origin["column"] and d.signature == origin["signature"]]
            if len(candidates) != 1:
                raise ValueError(f"{file}:{origin['line']}: stale or ambiguous origin")
            item = candidates[0]
            if (origin["language"] != self.files[file] or origin["definition"] is not item.definition
                    or not supported(item, origin["kind"])
                    or item.qualified and item.qualified != origin["qualified"]
                    or origin["kind"] != record["kind"]
                    or not namespace and any(origin[k] != record[k] for k in ("name", "access"))):
                raise ValueError(f"{item.key}: wrong native declaration, owner or language")
            self.observe(item, origin)
            if origin["kind"] != "macro":
                for key in origin["evidence"]:
                    if self.claimed.setdefault(key, record["id"]) != record["id"]:
                        raise ValueError(f"{item.key}: split compiler identity {key}")
            sites.append(item)
            if all(origin[field] == record[field] for field in fields):
                primary.append(item)
        if len(primary) != 1:
            raise ValueError("missing or ambiguous native primary declaration")
        item = primary[0]
        if record["kind"] in {"record", "enum"}:
            owner = min(sites, key=lambda site: owner_rank(
                site.file, site.line, site.column, site.name, prose(site.docs, ())["brief"],
                site.definition, tag=True))
            if owner is not item:
                raise ValueError(f"{item.key}: expected type owner at {owner.key}")
        if namespace:
            # Every origin was matched to the independently walked source
            # above. Reopenings can differ in spelling, language and export.
            scope = linkage_scope(record)
            if scope in self.namespaces:
                raise ValueError(f"{item.key}: split namespace contract for {item.qualified}")
            self.namespaces.add(scope)
            identity = ["namespace", scope]
            for opening in sites:
                if opening.docs and namespace_contract(prose(opening.docs, ())) != namespace_contract(record):
                    raise ValueError(f"{opening.key}: namespace prose conflicts with {item.key}")
        else:
            identity = [(item.file, item.line, item.column, item.name),
                        record["qualified"], record["kind"], item.signature]
        if record["id"] != "native-" + sha256(json.dumps(identity).encode()).hexdigest()[:32]:
            raise ValueError("wrong native identity")
        contract = prose(item.docs, {param["name"] for param in record.get("params", [])})
        if any(record.get(field) != contract.get(field) for field in ("brief", "description", "params", "returns")):
            raise ValueError(f"{item.key}: prose does not match the selected source")
        return sites
