"""Project original declarations at compiler locations, preserving identity through merging."""

from bisect import bisect_right
from collections import defaultdict
from functools import cache
from hashlib import sha256
from pathlib import Path
import json
import re

from sources import (
    MATERIALIZER, OUTPUT, docs_before, forward_tag, load_json, materializations, materialized_kind, materialized_name, native_identifier,
    nodes, parser, signature_start, syntax_input, text,
)


## GCC and Clang can coalesce these sites or retain only a reference to a binding.
LEXICAL = {
    "struct_specifier": "record", "union_specifier": "record", "class_specifier": "record",
    "enum_specifier": "enum", "enumerator": "enum-constant", "type_definition": "typedef",
    "preproc_def": "macro", "preproc_function_def": "macro", "using_declaration": "using",
    "alias_declaration": "typedef", "namespace_alias_definition": "namespace-alias",
    "namespace_definition": "namespace",
}
## The C grammar lacks C++ namespace and alias syntax.
C_SITES = "struct_specifier union_specifier enum_specifier enumerator type_definition preproc_def preproc_function_def"
## Variables, including function pointers, are distinguished by the compiler.
DECLARATORS = {"field_declaration", "declaration", "function_definition"}
## A named module is owned by a provider in the CMake P1689 dependency scan.
MODULE = re.compile(rb"(?m)^[ \t]*((?:export\s+)?module\s+([\w.:]+)\s*;)")


def prose(comment, parameters):
    """Retain authored paragraphs and split out checked named arguments, results and errors."""
    blocks = re.split(r"(?m)^[ \t]*[@\\](?=param\b|returns?\b|brief\b|details\b|throws?\b|exception\b)", comment)
    body = [blocks[0].strip()]
    params = {}
    returns, exceptions = [], []
    for block in blocks[1:]:
        tag, _, value = block.strip().replace("\t", " ").partition(" ")
        value = value.strip()
        if not value:
            raise ValueError(f"empty @{tag} documentation")
        if tag.startswith("param"):
            match = re.fullmatch(r"param(?:\[(?:in|out|in,out)\])?\s+(\w+)\s+(.+)", block.strip(), re.S)
            if not match or match[1] not in parameters or match[1] in params:
                raise ValueError(f"invalid, duplicate or orphan @{block.strip()}")
            params[match[1]] = match[2]
        elif tag in {"return", "returns"}:
            returns.append(value)
        elif tag in {"throw", "throws", "exception"}:
            exceptions.append("Throws " + value)
        else:
            body.append(value)
    brief, _, details = "\n\n".join(filter(None, body)).partition("\n\n")
    result = dict(brief=brief, description="\n\n".join(filter(None, [details, *exceptions])))
    if params:
        result["params"] = [dict(name=name, description=value) for name, value in params.items()]
    if returns:
        result["returns"] = "\n\n".join(returns)
    return result


def ancestors(node):
    """Walk from the smallest source token toward its enclosing declaration and owners."""
    while node:
        yield node
        node = node.parent


def inner_declarator(node):
    """Reference declarators have an unnamed child in the C++ grammar."""
    if node.type == "reference_declarator" and node.named_children:
        return node.named_children[-1]
    return node.child_by_field_name("declarator")


def callable_shape(data, node, declarator):
    """Preserve argument order, unnamed inputs, defaults and nested callback declarators."""
    outer = declarator
    while declarator:
        arguments = declarator.child_by_field_name("parameters")
        if arguments:
            formals = [dict(name=native_identifier(arg.child_by_field_name("declarator")) or "",
                            syntax=original(data, arg))
                       for arg in arguments.named_children if arg.type != "comment"]
            shape = {"formals": formals}
            result = node.child_by_field_name("type")
            trailing = next((child for child in declarator.named_children
                             if child.type == "trailing_return_type"), None)
            if trailing:
                shape["result_type"] = original(data, trailing).removeprefix("->").strip()
            elif result and outer.type != "parenthesized_declarator":
                # Include pointer/reference modifiers attached to the function name.
                suffix = data[outer.start_byte:declarator.start_byte].decode().strip()
                if re.fullmatch(r"[*& ]*", suffix):
                    parts = [original(data, child) for child in node.named_children
                             if child == result or (child.type == "type_qualifier" and
                                original(data, child) in {"const", "volatile"})]
                    shape["result_type"] = " ".join(parts) + suffix
            return shape
        declarator = inner_declarator(declarator)
    return {}


def original(data, node):
    """Slice the unmasked source, preserving aliases, template arguments and qualifiers."""
    return data[node.start_byte:node.end_byte].decode()


def written_name(data, declarator, name):
    """Recover an out-of-line owner or an explicitly specialized declarator."""
    while declarator:
        if declarator.type in {"qualified_identifier", "template_function", "template_method", "template_type"}:
            spelling = original(data, declarator)
            if name.startswith("operator ") and "::" + name + "(" in spelling:
                return spelling.partition("::" + name + "(")[0] + "::" + name
            return spelling
        declarator = inner_declarator(declarator)
    return name


def namespace_path(name):
    """Read individual identifiers in a compact opening, ignoring trivia and inline qualifiers."""
    if name.type != "nested_namespace_specifier":
        return text(name)
    return "::".join(namespace_path(child) for child in name.named_children
                     if child.type != "comment")


def scoped_name(data, node, label):
    """Keep complete written owners, including local classes and template specializations."""
    parts = [label]
    friend = False
    for parent in ancestors(node.parent):
        if parent.type == "friend_declaration":
            friend = True
        elif parent.type == "function_definition":
            declarator = parent.child_by_field_name("declarator")
            parts.append(written_name(data, declarator, native_identifier(declarator)) + "()")
        elif LEXICAL.get(parent.type) in {"record", "enum", "namespace"}:
            name = parent.child_by_field_name("name")
            if parent.type == "namespace_definition":
                parts.append(namespace_path(name) if name else "(anonymous namespace)")
            elif name and not friend:
                parts.append(original(data, name))
    return "::".join(reversed(parts))


def access_of(data, node):
    """Resolve original class visibility and enclosing module exports."""
    for parent in ancestors(node):
        if parent.type == "field_declaration_list":
            for sibling in reversed(parent.named_children):
                if sibling.start_byte < node.start_byte and sibling.type == "access_specifier":
                    return text(sibling)
            return "private" if parent.parent.type == "class_specifier" else "public"
        if parent.type in {"namespace_definition", "compound_statement"}:
            begin = data.rfind(b"\n", 0, parent.start_byte) + 1
            if data[begin:parent.start_byte].strip() == b"export":
                return "public"
            if parent.type == "compound_statement":
                break
    return "internal"


def lexical_reason(node, kind):
    """Limit source-only augmentation to sites absent from final compiler bindings."""
    if kind == "namespace":
        return "namespace reopening or nested namespace syntax"
    if kind in {"using", "namespace-alias", "typedef"}:
        return "lexical import or alias"
    if kind == "macro":
        if any(owner.type.startswith("preproc_if") for owner in ancestors(node)):
            return "guarded macro without an active definition"
    if kind in {"record", "enum"} and forward_tag(node):
        return "forward tag declaration"
    if kind in {"enum", "enum-constant"} and any(
            owner.type == "function_definition" for owner in ancestors(node)):
        return "local enumeration"
    return ""


class Source:
    """Hold the original bytes, grammar and offsets for exactly one compiler-accepted file."""

    def __init__(self, file, language):
        """Mask unsupported grammar without moving any declaration token."""
        self.file = file
        self.language = language
        self.data = Path(file).read_bytes()
        self.lines = self.data.decode().splitlines()
        self.offsets = [0, *(match.end() for match in re.finditer(rb"\n", self.data))]
        self.grammar = "c" if language == "C" else "cpp"
        self.masked = syntax_input(self.data)
        self.root = parser(self.grammar).parse(self.masked).root_node
        self.invocations = {line: match for match in materializations(self.data)
                            for line in range(self.line(match.start()), self.line(match.end()) + 1)}

    def line(self, offset):
        """Map a byte position to its one-based source line."""
        return bisect_right(self.offsets, offset)

    def site(self, begin, end, name, kind, qualified, access, definition, arguments=(), leading=True):
        """Attribute a leading comment only to the declaration that starts at this offset."""
        line = self.line(begin)
        start = self.offsets[line - 1]
        comment = docs_before(self.lines, line) if leading and not self.data[start:begin].strip() else ""
        signature = self.data[begin:end].decode().strip()
        if not name or not signature or not qualified:
            raise ValueError(f"empty {kind} identity at line {line}")
        if access not in {"internal", "public", "private", "protected"}:
            raise ValueError(f"invalid {kind} access {access!r} at line {line}")
        return dict(file=self.file, line=line, column=begin - start + 1, name=name, kind=kind,
                    qualified=qualified, signature=signature, language=self.language, access=access,
                    definition=definition, evidence=[], **prose(comment, arguments))

    def declaration(self, node, kind, symbol=None, offset=None):
        """Follow the declared identifier, skipping referenced types in C and C++ declarators."""
        access = symbol["access"] if symbol else ""
        name_node = node.child_by_field_name("name")
        leading = True
        arguments = ()
        shape = {}
        if node.type in DECLARATORS or node.type == "type_definition":
            declarators = node.children_by_field_name("declarator")
            if len(declarators) == 1:
                declarator = declarators[0]
            else:
                declarator = next((part for part in declarators if offset is not None
                                   and part.start_byte <= offset < part.end_byte), None)
            if not declarator:
                raise ValueError(f"ambiguous {kind} declarator at line {self.line(node.start_byte)}")
            leading = declarator == declarators[0]
            base = node.child_by_field_name("type")
            if (base and base.start_byte == node.start_byte and base.child_by_field_name("name")
                    and base.child_by_field_name("body")):
                leading = False  # The declaration starts with a named type definition.
            name_node = declarator
            if kind == "function":
                shape = callable_shape(self.data, node, declarator)
                arguments = {arg["name"] for arg in shape.get("formals", [])}
            if kind == "variable" and node.type == "field_declaration" and not any(
                    child.type == "storage_class_specifier" and text(child) == "static"
                    for child in node.children):
                kind = "field"
        elif kind == "using":
            name_node = node.named_children[-1]
        elif kind == "macro" and node.child_by_field_name("parameters"):
            arguments = {text(child) for child in node.child_by_field_name("parameters").named_children}
        name = native_identifier(name_node)
        if kind == "namespace" and name_node:
            name = text(name_node)
        if not name and not symbol and kind in {"enum", "record", "namespace"}:
            return None
        if symbol and kind == "namespace":
            # An A::B declaration can also produce a separate intermediate A binding.
            parts = namespace_path(name_node).split("::") if name_node else []
            if symbol["name"] not in parts:
                raise ValueError(f"unresolved namespace {symbol['name']} at {name!r}")
            if symbol["name"] != parts[-1]:
                return None
        if symbol and kind not in {"namespace", "using"}:
            raw = re.sub(r"@[\w.]+", "", symbol["name"])
            if raw != name and not (kind == "function" and
                                    (raw.startswith(name + "<") or
                                     raw.startswith("operator ") and name.startswith("operator ") or
                                     raw.replace(" ", "") == name.replace(" ", ""))):
                raise ValueError(f"compiler name {raw!r} disagrees with source {name!r}")
        body = node.child_by_field_name("body")
        definition = bool(body and kind in {"function", "record", "enum"})
        start = node
        while start.parent and start.parent.type in {"template_declaration", "friend_declaration"}:
            start = start.parent
        begin = signature_start(self.data, self.masked, start)
        end = body.start_byte if body else node.end_byte
        if kind == "macro":
            qualified = name
        elif kind == "namespace":
            qualified = scoped_name(self.data, node, namespace_path(name_node))
        elif kind in {"record", "enum"}:
            qualified = scoped_name(self.data, node, original(self.data, name_node))
        elif node.type in DECLARATORS:
            # Clang omits template argument lists in qualifiedName while
            # GCC expands aliases. Keep the owner's actual source spelling.
            qualified = scoped_name(self.data, node, written_name(self.data, name_node, name))
        else:
            qualified = scoped_name(self.data, node, name)
        # Export applies to declarations inside a reopened namespace. An
        # enumerator instead has the access of its enclosing enum declaration.
        if kind == "namespace":
            access = "internal"
        elif kind == "enum-constant" or access in {"", "none"}:
            access = access_of(self.data, node)
        if kind == "record":
            for clause in node.named_children:
                if clause.type == "base_class_clause":
                    shape["bases"] = [original(self.data, child) for child in clause.named_children
                                      if child.type not in {"access_specifier", "comment"}]
        return self.site(begin, end, name, kind, qualified, access, definition, arguments, leading) | shape

    def observed(self, symbol, location):
        """Start at the compiler's identifier, retaining only the matching declaration role."""
        line, column = location["line"], location["column"]
        if not 1 <= line <= len(self.lines) or not 1 <= column <= len(self.lines[line - 1].encode()) + 1:
            raise ValueError(f"invalid compiler position {line}:{column}")
        kind = symbol["kind"]
        offset = self.offsets[line - 1] + column - 1
        invocation = self.invocations.get(line)
        if invocation and invocation.start() <= offset <= invocation.end():
            name = materialized_name(invocation)
            if invocation[1] == b"TORCH_MODULE" and (kind != "record" or name != symbol["name"]):
                return None  # Torch also injects aliases and constructors.
            if name != symbol["name"] or kind != materialized_kind(invocation):
                raise ValueError(f"unexpected expansion of {invocation[1]!r} at line {line}")
            definition = invocation[1] != b"MMLTK_RASTER_CUDA_LAUNCHER"
            access = symbol["access"] if symbol["access"] not in {"", "none"} else "internal"
            # A macro argument may name the generated function, while the
            # function's own named parameters exist only in the expansion.
            formals = location.get("formals", [])
            if not isinstance(formals, list) or not all(isinstance(p, str) and p for p in formals):
                raise ValueError(f"invalid compiler formal names for {name} at line {line}")
            return self.site(invocation.start(), invocation.end(), name, kind, symbol["qualified"],
                             access, definition, formals)
        if re.match(r"\s*TORCH_LIBRARY_(?:IMPL|FRAGMENT)\(", self.lines[line - 1]):
            return None  # Static registration objects, with no authored declaration.
        token = self.root.descendant_for_byte_range(offset, min(offset + 1, len(self.data)))
        for node in ancestors(token):
            if node.type == "friend_declaration" and kind == "record":
                # An access grant can supply the compiler's first location for a
                # class. Its contract belongs to the class's own declaration.
                return None
            role = LEXICAL.get(node.type)
            if node.type == "concept_definition":
                role = "concept"
            if role != kind and not (node.type in DECLARATORS and kind in {"function", "field", "variable"}):
                continue
            body = node.child_by_field_name("body")
            if body and offset >= body.start_byte:
                break
            return self.declaration(node, kind, symbol, offset)
        raise ValueError(f"unresolved {kind} {symbol['name']} at {line}:{column}")

    def lexical(self, modules):
        """Add only permitted lexical sites, independently of the coverage inventory."""
        if self.grammar == "cpp":
            for template in nodes("cpp", self.root, "template_declaration"):
                decl = template.named_children[-1]
                if decl.type != "declaration":
                    continue
                init = decl.child_by_field_name("declarator")
                # GCC can retain only the final definition on a function
                # template. Require the same declared signature below.
                if init and init.type == "function_declarator":
                    yield dict(self.declaration(decl, "function"),
                               lexical_origin="function template prototype")
                    continue
                # Partial specializations belong to the primary variable
                # template, outside the namespace bindings visited by GCC.
                if not init or init.type != "init_declarator":
                    continue
                target = init.child_by_field_name("declarator")
                if target and target.type in {"template_function", "template_type"}:
                    yield dict(self.declaration(decl, "variable"),
                               lexical_origin="variable template specialization")
        for match in MODULE.finditer(self.data):
            if not match[1].startswith(b"export") and b":" not in match[2]:
                continue
            name = match[2].decode()
            if name not in modules:
                raise ValueError(f"module {name} has no CMake provider in its compiler graph")
            access = "public" if match[1].startswith(b"export") else "internal"
            site = self.site(match.start(1), match.end(1), name, "module", name, access, True)
            yield dict(site, lexical_origin="CMake module provider")
        # MrDocs can retain just an opaque C tag in a public header. The
        # implementation supplies the complete type and its private fields.
        c_unit = self.grammar == "c" and self.file.endswith(".c")
        if c_unit:
            for node in nodes("c", self.root, "field_declaration"):
                for field in node.children_by_field_name("declarator"):
                    yield dict(self.declaration(node, "field", offset=field.start_byte),
                               lexical_origin="C implementation field")
        module_unit = MODULE.search(self.data)
        kinds = C_SITES if self.grammar == "c" else " ".join(LEXICAL)
        for node in nodes(self.grammar, self.root, kinds):
            kind = LEXICAL[node.type]
            reason = lexical_reason(node, kind)
            if c_unit and kind == "record" and node.child_by_field_name("body"):
                reason = "C implementation type"
            if module_unit and kind in {"enum", "enum-constant"}:
                # Imported namespace bindings can hide a module's own enum
                # from the final traversal of the GCC namespace declaration.
                if kind == "enum-constant" or node.child_by_field_name("body"):
                    reason = "module enumeration"
            if not reason:
                continue
            site = self.declaration(node, kind)
            if site:
                yield dict(site, lexical_origin=reason)


def locations(corpus, files):
    """Keep each front end's symbol identity and all of its individual source positions."""
    if not isinstance(corpus, list) or {s["compiler"] for s in corpus} != {"gcc", "clang"}:
        raise ValueError("expected both compiler projections from patched MrDocs")
    grouped = defaultdict(list)
    seen = set()
    for symbol in corpus:
        if not symbol["name"] and symbol["kind"] in {"namespace", "enum", "record"}:
            continue  # The contained named fields and enumerators have their own sites.
        if not all(symbol[key] for key in ("name", "qualified", "origins", "id")):
            raise ValueError(f"missing compiler identity or location: {symbol}")
        identity = symbol["compiler"] + "-" + symbol["id"]
        if identity in seen:
            raise ValueError(f"duplicate compiler identity {identity}")
        seen.add(identity)
        for location in symbol["origins"]:
            if location["file"] not in files:
                raise ValueError(f"unexpected MrDocs source: {location}")
            grouped[location["file"]].append((symbol, identity, location))
    return grouped


def coordinates(site):
    """Keep adjacent declarations, same-line overloads and individual declarators distinct."""
    return site["file"], site["line"], site["column"], site["name"]


def linkage_scope(site):
    """File-local owners with equal spelling in different translation units stay distinct."""
    name = site["qualified"]
    local = (site["language"] == "C" or "(anonymous namespace)" in name or
             "{anonymous}" in name or "()::" in name)
    return site["file"] if local else "", name


@cache
def c_headers(file):
    """Resolve quoted includes in the C unit's actual search order for opaque handles."""
    source = Path(file).resolve()
    command, = (entry for entry in load_json(OUTPUT / "native/compile_commands.json")
                if Path(entry["file"]) == source)
    directories = [source.parent]
    flags = iter(command["arguments"])
    for flag in flags:
        if flag.startswith("-I"):
            directories.append(Path(command["directory"]) / (flag[2:] or next(flags)))
    headers = set()
    for name in re.findall(r'(?m)^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', source.read_text()):
        for directory in directories:
            path = directory / name
            if path.is_file():
                headers.add(path.resolve())
                break
    return headers


def same_tag(forward, definition):
    """Require shared scope or a direct C include of the matching opaque declaration."""
    if linkage_scope(forward) == linkage_scope(definition):
        return True
    return (definition["language"] == "C" and definition["kind"] == "record"
            and forward["qualified"] == definition["qualified"] and "::" not in definition["qualified"]
            and Path(forward["file"]).resolve() in c_headers(definition["file"]))


def namespace_contract(site):
    """Compare prose after wrapping, keeping the brief, details and result separate."""
    return tuple(" ".join(site.get(field, "").split()) for field in ("brief", "description", "returns"))


def template_key(site):
    """Identify a local function template by its complete declared token sequence."""
    if site["kind"] != "function" or not re.match(r"template\s*<", site["signature"]):
        return None
    data = site["signature"].removesuffix(";").encode() + b";"
    root = parser("cpp").parse(data).root_node
    if root.has_error or root.named_child_count != 1:
        return None
    template = root.named_children[0]
    if template.type != "template_declaration":
        return None
    declaration = template.named_children[-1]
    function = declaration.child_by_field_name("declarator")
    if not function or function.type != "function_declarator":
        return None

    def tokens(node):
        """Ignore defaults, argument names and top-level const on by-value parameters."""
        if not node.child_count:
            if node.type != "comment":
                yield node.text
            return
        parameter = node.type in {"parameter_declaration", "optional_parameter_declaration"}
        argument = parameter and node.parent.type == "parameter_list"
        declarator = node.child_by_field_name("declarator") if argument else None
        for child in node.children:
            if parameter and child.type == "=":
                break
            if argument and (not declarator or declarator.type == "identifier"):
                if child == declarator or child.type == "type_qualifier" and child.text == b"const":
                    continue
            if child.type == "identifier" and node.type in {"reference_declarator", "pointer_declarator"}:
                continue
            yield from tokens(child)

    return site["file"], site["qualified"], tuple(tokens(template))


def merge_origins(sites):
    """Join compiler identities at shared sites and namespace openings by semantic scope."""
    parent = {}
    first = {}
    namespaces = {}
    tags = defaultdict(list)
    prototypes = defaultdict(list)

    def root(key):
        """Find the representative of a declaration joined through one or both compilers."""
        while key != parent[key]:
            parent[key] = parent[parent[key]]
            key = parent[key]
        return key

    for key in sorted(sites):
        site = sites[key]
        parent[key] = key
        if site["kind"] == "namespace":
            # A compiler may report just the first opening in each translation
            # unit. Nested and compact syntax describe the same qualified path.
            parent[key] = namespaces.setdefault(linkage_scope(site), key)
            continue
        if site["kind"] in {"enum", "record"}:
            tags[site["kind"], site["qualified"]].append(key)
        if site["kind"] == "function" and not site["evidence"]:
            signature = template_key(site)
            if not signature:
                raise ValueError(f"unrecognized template prototype at {key}")
            prototypes[signature].append(key)
        if site["kind"] == "macro":
            continue  # Each directive has its own source contract.
        for identity in site["evidence"]:
            prior = first.setdefault(identity, key)
            parent[root(key)] = root(prior)

    for keys in tags.values():
        definitions = [key for key in keys if sites[key]["definition"]]
        forwards = {}
        for key in keys:
            if sites[key]["definition"]:
                continue
            targets = {root(d) for d in definitions if same_tag(sites[key], sites[d])}
            if len(targets) == 1:
                parent[root(key)] = targets.pop()
            elif not targets:
                scope = linkage_scope(sites[key])
                parent[root(key)] = root(forwards.setdefault(scope, key))

    if prototypes:
        matches = defaultdict(list)
        scopes = {key[:2] for key in prototypes}
        for key, site in sites.items():
            if site["definition"] and site["evidence"] and (site["file"], site["qualified"]) in scopes:
                signature = template_key(site)
                if signature in prototypes:
                    matches[signature].append(key)
        for signature, keys in prototypes.items():
            if len(matches[signature]) != 1:
                raise ValueError(f"no unique compiler definition for template prototypes at {keys}")
            for key in keys:
                parent[root(key)] = root(matches[signature][0])

    records = defaultdict(list)
    for key in parent:
        records[root(key)].append(sites[key])
    return records.values()


def owner_rank(file, line, column, name, brief, definition, *, tag):
    """Prefer existing prose, otherwise put an undocumented type on its body before a forward."""
    return (not brief, tag and not brief and not definition,
            Path(file).suffix not in {".h", ".hpp", ".cuh", ".cppm"},
            definition, (file, line, column, name))


def record(origins):
    """Select the documented declaration without losing evidence for any secondary site."""
    origins.sort(key=coordinates)
    namespace = origins[0]["kind"] == "namespace"
    candidates = origins
    if namespace:
        scope = linkage_scope(origins[0])
        if any(site["kind"] != "namespace" or linkage_scope(site) != scope for site in origins):
            raise ValueError(f"unrelated namespace openings at {list(map(coordinates, origins))}")
        documented = [site for site in origins if any(namespace_contract(site))]
        if len({namespace_contract(site) for site in documented}) > 1:
            paths = ", ".join(f"{s['file']}:{s['line']}:{s['column']}" for s in documented)
            raise ValueError(f"{scope[1]}: conflicting namespace documentation at {paths}")
        candidates = documented or origins
    elif len({(site["name"], site["kind"], site["access"]) for site in origins}) != 1:
        raise ValueError(f"inconsistent declarations at {list(map(coordinates, origins))}")
    if origins[0]["kind"] in {"enum", "record"} and len({site["qualified"] for site in origins}) > 1:
        raise ValueError(f"inconsistent tag owners at {list(map(coordinates, origins))}")
    if sum(site["definition"] for site in origins) > 1:
        raise ValueError(f"multiple definitions at {list(map(coordinates, origins))}")
    chosen = min(candidates, key=lambda item: owner_rank(
        *coordinates(item), item["brief"], item["definition"], tag=item["kind"] in {"record", "enum"}))
    identity = (["namespace", scope] if namespace else
                [coordinates(chosen), chosen["qualified"], chosen["kind"], chosen["signature"]])
    digest = sha256(json.dumps(identity).encode()).hexdigest()[:32]
    result = {key: value for key, value in chosen.items()
              if key not in {"column", "definition", "lexical_origin", "evidence"}}
    if namespace:
        # Two identical openings can share a line and differ only by column.
        result["column"] = chosen["column"]
    for origin in origins:
        origin["evidence"].sort()
        for field in ("brief", "description", "params", "returns", "formals", "result_type", "bases"):
            origin.pop(field, None)
    return dict(result, id="native-" + digest, origins=origins)


def registration_links(records):
    """Resolve a compiler-observed reflection overload to one type and the macro defining it."""
    owners = defaultdict(list)
    registrations = []
    for item in records:
        if item["kind"] in {"macro", "enum", "record"}:
            owners[item["kind"], item["qualified"]].append(item["id"])
        elif item["kind"] == "function" and item["signature"].startswith("MMLTK_REFLECT_"):
            registrations.append(item)
    for item in registrations:
        match = MATERIALIZER.fullmatch(item["signature"].encode())
        if not match or materialized_name(match) != item["name"]:
            continue
        scope, sep, name = item["qualified"].rpartition("::")
        if name != item["name"] or not all(o["evidence"] for o in item["origins"]):
            continue
        role = "enum" if match[1] == b"MMLTK_REFLECT_ENUM" else "record"
        target = scope + sep + match[2].decode().strip()
        types = owners[role, target]
        macros = owners["macro", match[1].decode()]
        if len(types) == len(macros) == 1:
            yield item["id"], [types[0], macros[0]]


def project(corpus, files, accepted, modules, work):
    """Release each source tree after projection and refuse to publish unresolved observations."""
    grouped = locations(corpus, files)
    sites = {}
    issues = []
    for file in sorted(accepted | grouped.keys()):
        source = Source(file, files[file])
        for symbol, identity, location in grouped[file]:
            try:
                site = source.observed(symbol, location)
                if not site:
                    continue
                prior = sites.setdefault(coordinates(site), site)
                if any(prior[field] != site[field] for field in
                       ("kind", "qualified", "signature", "definition", "access")):
                    raise ValueError(f"conflicting compiler metadata at {coordinates(site)}")
                if identity not in prior["evidence"]:
                    prior["evidence"].append(identity)
            except ValueError as cause:
                issues.append(f"{file}:{location['line']}:{location['column']}: {identity}: {cause}")
        try:
            for site in source.lexical(modules.get(file, ())):
                sites.setdefault(coordinates(site), site)
        except ValueError as cause:
            issues.append(f"{file}: {cause}")
    unresolved = work / "unresolved.json"
    unresolved.write_text(json.dumps(sorted(set(issues)), indent=2))
    if issues:
        raise ValueError(f"{len(issues)} unresolved native observations in {unresolved}: {issues[0]}")
    records = {}
    for origins in merge_origins(sites):
        symbol = record(origins)
        if symbol["id"] in records:
            raise ValueError(f"duplicate projected identity {symbol['id']}")
        records[symbol["id"]] = symbol
    for identity, targets in registration_links(records.values()):
        records[identity]["links"] = targets
    yield from records.values()
