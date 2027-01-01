"""Select production inputs from Git before consulting any compiler output."""

from dataclasses import dataclass
from functools import cache
from hashlib import sha256
from html.parser import HTMLParser
from importlib import import_module
from pathlib import Path
import json
import re
import subprocess

from tree_sitter import Language, Parser, Query, QueryCursor


## All paths in the stream and inventory are relative to the checkout.
OUTPUT = Path("build/docs")
## The host signs this tree. Documentation stays outside the signed inputs.
DMA = "platform/gpu-dma/"
## build-package verifies these mirrors against upstream headers byte-for-byte.
MIRRORS = {DMA + "uapi/" + name for name in (
    "linux/io_uring.h", "linux/io_uring/zcrx.h", "nv_drm_common_ioctl.h"
)}
## The wrapper compiles the diagnostic directly. Docker builds the compiler plugin.
NON_CMAKE = {
    "diagnostic": Path("tools/diagnostics/model_inspect.cpp"),
    "plugin": Path("tools/docs/native/gcc.cpp"),
}
## Preserve multiline macro operands, including a nested call, within one declaration.
OPERANDS = rb"\s*\(((?:[^();]|\([^();]*\))*)\)"
## Macros defining named declarations at an invocation rather than decorating one.
MATERIALIZER = re.compile(
    rb"\b(TORCH_MODULE|MMLTK_(?:REFLECT_ENUM|REFLECT_FIELDS|VALUE_ANNOTATION|"
    rb"RASTER_CUDA_LAUNCHER|DRAW_CUDA_DEFINE_LAUNCHER|ML_LAYERS_DEFINE_(?:"
    rb"(?:STATIC|DYNAMIC)_SHM_COL2IM_KERNEL|COL2IM_(?:BLOCKSIZE_AWARE|DYNAMIC)_LAUNCHER)))"
    + OPERANDS + rb"(?:[ \t]*;)?"
)
## Include continuations when protecting directives from declaration grammar rewrites.
DIRECTIVE = re.compile(rb"(?m)^[ \t]*#[^\n]*(?:(?<=\\)\n[^\n]*)*")
## Language identity is shared by extraction and source reconciliation.
LANGUAGE = {
    ".h": "C++", ".hpp": "C++", ".hh": "C++", ".cpp": "C++", ".cppm": "C++",
    ".cc": "C++", ".cxx": "C++", ".inc": "C++", ".ixx": "C++", ".c": "C",
    ".cu": "CUDA", ".cuh": "CUDA", ".rs": "Rust", ".py": "Python",
    ".js": "JavaScript", ".mjs": "JavaScript", ".html": "JavaScript", ".cmake": "CMake",
    ".sh": "Bash", ".bash": "Bash", ".wgsl": "WGSL",
}
## Build recipes, assets and configuration carry no API declarations.
ASSETS = set("""
.md .txt .hcl .json .ini .toml .lock .scss .css .png .svg .ico .woff2 .ttf
.otf .onnx .patch .service .socket .timer .rules .conf .policy .sha256 .yml .yaml
""".split())


def production(path):
    """Match the fixture and test-only paths removed from production targets."""
    return not (
        set(path.parts) & {"tests", "test_support", "fixtures", "third_party"}
        or any(part.endswith("_tests") for part in path.parts)
        or path.name in {"test_support.rs", "tests.rs", "fixture.rs", "fixtures.rs"}
        or path.name.endswith("_fixture.rs") or str(path) in MIRRORS
        or path.stem == "rfdetr_baseline_session" and path.parent == Path("tools/oracle")
        or path.name.endswith("_tests.rs") or ".test." in path.name
    )


class InlineScripts(HTMLParser):
    """Mask markup while keeping every JavaScript byte at its original offset."""

    def __init__(self, data):
        """Track character offsets in the parser's original Unicode input."""
        super().__init__()
        source = data.decode()
        self.starts = [0, *(m.end() for m in re.finditer("\n", source))]
        self.active = self.found = False
        self.parts = []
        self.source = source
        self.feed(source)
        self.close()
        if self.active:
            raise ValueError("unterminated inline script")

    def handle_starttag(self, tag, attrs):
        """Exclude external sources and non-JavaScript data blocks."""
        if tag == "script":
            attrs = dict(attrs)
            self.active = "src" not in attrs and attrs.get("type", "").lower() in {
                "", "module", "text/javascript", "application/javascript"
            }

    def handle_endtag(self, tag):
        """Close the current embedded language region."""
        if tag == "script":
            self.active = False

    def handle_data(self, data):
        """Record only the exact script ranges, never strings in markup."""
        if self.active and data.strip():
            line, column = self.getpos()
            start = self.starts[line - 1] + column
            self.parts.append((start, start + len(data)))
            self.found = True

    def javascript(self):
        """Keep byte offsets stable across multibyte characters outside script tags."""
        cursor = 0
        chunks = []
        for start, end in self.parts:
            chunks.append(erased(self.source[cursor:start].encode()))
            chunks.append(self.source[start:end].encode())
            cursor = end
        return b"".join(chunks)


def source_bytes(file):
    """Load the authored language region for a complete source or HTML host."""
    data = Path(file).read_bytes()
    return InlineScripts(data).javascript() if file.endswith(".html") else data


def tracked():
    """Report missing or unknown source candidates even during a partial preview."""
    names = subprocess.check_output(["git", "-c", f"safe.directory={Path.cwd()}",
                                     "ls-files", "-z", "--", ".", ":!third_party",
                                     ":!website/published"]).decode().split("\0")
    files, errors = {}, []
    for name in filter(None, names):
        path = Path(name)
        if not production(path) or name.startswith("docs/"):
            continue
        if path.name.startswith(("Dockerfile", ".")) or (path.suffix in ASSETS and path.name != "CMakeLists.txt") or (
            path.name in {"LICENSE", "NOTICE", "VERSION", "Makefile", "Kbuild"}
            or name.startswith(DMA + "licenses/")
        ):
            continue
        if not path.is_file() or path.is_symlink():
            errors.append(f"{name}: missing or indirect tracked source")
            continue
        language = "CMake" if path.name == "CMakeLists.txt" else LANGUAGE.get(path.suffix)
        if path.suffix == ".html" and not source_bytes(name):
            continue
        if not language:
            with path.open("rb") as stream:
                header = stream.readline(256)
            if header.startswith(b"#!"):
                if b"python3" in header:
                    language = "Python"
                elif b"bash" in header or header.endswith(b"/sh\n"):
                    language = "Bash"
        if not language:
            errors.append(f"{name}: unclassified tracked input")
            continue
        if name.startswith(DMA) and path.suffix == ".h":
            language = "C"
        files[name] = language
    return files, errors


@cache
def parser(grammar):
    """Keep each grammar loaded across files while releasing individual trees."""
    return Parser(Language(import_module("tree_sitter_" + grammar).language()))


@cache
def declaration_query(grammar, kinds):
    """Compile a grammar-wide declaration query once per source language."""
    expression = "[" + " ".join(f"({kind})" for kind in kinds.split()) + "] @decl"
    return Query(parser(grammar).language, expression)


def nodes(grammar, root, kinds):
    """Select all matching nodes independently of traversal and visibility policy."""
    cursor = QueryCursor(declaration_query(grammar, kinds))
    return sorted(cursor.captures(root).get("decl", []), key=lambda node: node.start_byte)


def text(node):
    """Read original UTF-8 spelling rather than normalizing syntax."""
    return node.text.decode()


def docs_before(lines, line):
    """Read a contiguous documentation block immediately preceding a declaration."""
    before = line - 2
    block = []
    if before >= 0 and lines[before].rstrip().endswith("*/"):
        while before >= 0:
            part = lines[before].strip()
            block.append(part.removesuffix("*/").removeprefix("/**").lstrip("* ").rstrip())
            if part.startswith("/*"):
                return "\n".join(reversed(block)).strip() if part.startswith("/**") else ""
            before -= 1
        return ""
    while before >= 0:
        part = lines[before].strip()
        if not part.startswith(("##", "///")):
            break
        block.append(part.lstrip("#/ "))
        before -= 1
    return "\n".join(reversed(block)).strip()


@dataclass
class Declaration:
    """Keep the start and name lines so multi-line declarations match compiler spans."""

    ## Original checkout file, shared with the rendered source link.
    file: str
    ## First line of the handwritten declaration.
    line: int
    ## Unqualified name from the source.
    name: str
    ## Syntactic declaration role.
    kind: str
    ## Verbatim source without function bodies.
    signature: str
    ## Lexical owner within the source.
    owner: str = ""
    ## Compiler or script documentation text.
    docs: str = ""
    ## Access as declared, including restricted visibility.
    access: str = "internal"
    ## Last eligible compiler location, when different from line.
    name_line: int = 0
    ## Explain named syntax without a distinct compiled item for the production target.
    lexical_origin: str = ""
    ## One-based UTF-8 offset of the first declaration token on its line.
    column: int = 1
    ## One-based character column of the authored name for Rust spans.
    name_column: int = 1

    @property
    def key(self):
        """Identify pinned declarations without modifying the signed package."""
        return f"{self.file}:{self.line}:{self.name}"

    def symbol(self, language):
        """Split the leading paragraph from details and preserve Markdown."""
        qualified = "::".join(filter(None, (self.owner or self.file, self.name)))
        identity = [self.file, self.line, qualified, self.kind, self.signature]
        digest = sha256(json.dumps(identity).encode()).hexdigest()[:32]
        brief, _, details = self.docs.strip().partition("\n\n")
        return dict(id="source-" + digest, name=self.name, qualified=qualified,
                    kind=self.kind, language=language, file=self.file, line=self.line,
                    signature=self.signature, brief=brief, description=details, access=self.access)


@dataclass
class NativeDeclaration(Declaration):
    """Retain the exact specialization, qualification and definition at a native site."""

    ## Distinguish template specializations and local declarations under distinct functions.
    qualified: str = ""
    ## Only a tag or function with a body, a module or a defining invocation counts.
    definition: bool = False


def unique_object(pairs):
    """Reject duplicate JSON keys instead of retaining the last record."""
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate key {key!r}")
        result[key] = value
    return result


def load_json(path):
    """Parse UTF-8 manifests without silently overwriting prior entries."""
    return json.loads(path.read_text(), object_pairs_hook=unique_object)


def valid_text(value):
    """Treat whitespace, placeholders and punctuation-only strings as missing prose."""
    return (isinstance(value, str) and any(c.isalnum() for c in value)
            and not re.fullmatch(r"\s*(?:todo|tbd|fixme|n/a|placeholder|documentation pending|"
                                 r"pending|undocumented|no documentation)[.!\s]*", value, re.I))


def valid_record(record):
    """Keep malformed optional metadata and invalid source identities out of the join."""
    fields = "id name qualified kind language file signature access".split()
    if not isinstance(record, dict) or not all(
            isinstance(record.get(k), str) and record[k].strip() for k in fields):
        return False
    if record["access"] not in {"public", "private", "protected", "internal"}:
        return False
    if not re.fullmatch(r"(?:source|native)-[0-9a-f]{32}", record["id"]):
        return False
    if not all(isinstance(record.get(k), str) for k in ("brief", "description")):
        return False
    if type(record.get("line")) is not int or record["line"] < 1:
        return False
    if "returns" in record and not valid_text(record["returns"]):
        return False
    for key in ("params", "links", "origins"):
        if not isinstance(record.get(key, []), list):
            return False
    names = set()
    for param in record.get("params", []):
        if not isinstance(param, dict) or not all(valid_text(param.get(k)) for k in ("name", "description")):
            return False
        if param["name"] in names or param["name"] != param["name"].strip():
            return False
        names.add(param["name"])
    for loc in record.get("origins", []):
        if not isinstance(loc, dict) or not isinstance(loc.get("file"), str):
            return False
        if type(loc.get("line")) is not int or loc["line"] < 1:
            return False
    links = record.get("links", [])
    return all(isinstance(key, str) and key.strip() for key in links) and len(set(links)) == len(links)


def erased(data):
    """Replace unsupported syntax with spaces, preserving byte and line coordinates."""
    return data.translate(b" " * 10 + b"\n" + b" " * 245)


def blank(match):
    """Erase a complete regular expression match without shifting later declarations."""
    return erased(match[0])


def materialized_name(match):
    """Keep the actual declared identifier, including an explicit launcher argument."""
    if match[1] == b"MMLTK_REFLECT_FIELDS":
        return "materialized_field_policies"
    if match[1] == b"MMLTK_REFLECT_ENUM":
        return "materialized_enum_entries"
    return match[2].split(b",")[0].decode().strip()


def materialized_kind(match):
    """Distinguish generated type and concept declarations from functions."""
    if match[1] == b"TORCH_MODULE":
        return "record"
    if match[1] == b"MMLTK_VALUE_ANNOTATION":
        return "concept"
    return "function"


def materializations(data):
    """Keep only invocation sites, excluding definitions and continued directive bodies."""
    directives = iter(DIRECTIVE.finditer(data))
    directive = next(directives, None)
    for match in MATERIALIZER.finditer(data):
        while directive and directive.end() <= match.start():
            directive = next(directives, None)
        if directive and directive.start() <= match.start():
            continue
        if not data[data.rfind(b"\n", 0, match.start()) + 1:match.start()].strip():
            yield match


def syntax_input(data):
    """Keep preprocessor directives and their continuation bytes completely intact."""
    # An extern "C" linkage block can span two distinct preprocessor regions.
    data = re.sub(rb'(?m)^#ifdef __cplusplus\n(extern "C" \{|\})\n#endif\b',
                  lambda m: blank(m).split(b"\n")[0] + b"\n" + m[1] + b"\n      ", data)
    # Retain conditional elements in comma-delimited aggregate initializers.
    data = re.sub(rb"(?m)(?<=,\n)(#if[^\n]*)(\n(?:[^#;]+\n))(#endif)(?=\s*};)",
                  lambda m: b" " * len(m[1]) + m[2] + b" " * len(m[3]), data)
    parts, begin = [], 0
    for directive in DIRECTIVE.finditer(data):
        if begin < directive.start():
            parts.append(mask_source(data[begin:directive.start()]))
        parts.append(directive[0])
        begin = directive.end()
    parts.append(mask_source(data[begin:]))
    return b"".join(parts)


def mask_source(data):
    """Mask declaration decorators unsupported by the ordinary C++ grammar."""
    # Normalize pointer-to-member fields and explicit object parameters to the
    # grammar's ordinary pointer and parameter syntax at identical offsets.
    data = re.sub(rb"\b\w+::(?=\*)", blank, data)
    data = re.sub(rb"(?<=\()this(?=\s+\w)", blank, data)
    data = re.sub(rb"(?<==)([ \t]*)\{\}(?=\s*[,)])", lambda m: m[1] + b"0 ", data)
    data = re.sub(rb"\^\^(?:\w+::)*\w+(?:<[\w: ,]+>)?", lambda m: b"X" + blank(m)[1:], data)
    data = re.sub(rb"\bdecltype\(\w+\)(?=\{\}\s*\()", lambda m: b"X" + blank(m)[1:], data)
    # Both contextual keywords are also used as ordinary function and object
    # names. Only a named module, header unit or module fragment is a directive.
    data = re.sub(rb'(?m)^[ \t]*(?:export[ \t]+)?(?:module|import)\b'
                  rb'(?:[ \t]+(?:[\w.:]+|<[^>\n]+>|"[^"\n]+"))?[ \t]*(?=;)', blank, data)
    data = re.sub(rb"(?m)^[ \t]*export\b", blank, data)
    data = MATERIALIZER.sub(lambda m: blank(m)[:-1] + b";", data)
    data = re.sub(rb"\[\s*\[\s*=[\s\S]*?\]\s*\]", blank, data)
    data = re.sub(rb"(?<=\])(\s+)consteval(?=\s*->)", lambda m: m[1] + b"()       ", data)
    data = re.sub(rb"\^\^|\btemplate(?=\s+for\b)|(?<=\])\s+consteval(?=\s*\{)", blank, data)
    # Isolate CUDA execution configuration and conditional throw expressions
    # without masking either operand or changing the authored signature.
    data = re.sub(rb"<<<[^;{}]*?>>>(?=\s*\()", blank, data)
    data = re.sub(rb"([?:]\s*)throw(?=\s+[\w:])", lambda m: m[1] + b"     ", data)
    data = re.sub(rb"\[:[^\n;]*?:\]", lambda m: b"X" + blank(m)[1:], data)
    # A declaration as a for-loop condition is accepted by GCC. Expose the
    # condition initializer to the grammar without the local binding.
    data = re.sub(rb"(\bfor\s*\([^;)\n]*;)(\s*(?:const\s+)?auto\s*\*?\s*\w+\s*=)",
                  lambda m: m[1] + erased(m[2]), data)
    decorators = (
        rb"__(?:host|device|global|forceinline|shared|constant|grid_constant)__|CUDA(?:RT)?_CB|"
        rb"__(?:init|exit|user|iomem|packed|aligned|force|must_check|always_inline)|"
        rb"MMLTK_(?:MAX_BYTES|MIN_BYTES|MAX_ITEMS|MINIMUM(?:_VALUE)?|MAXIMUM|"
        rb"FINITE|UNIT_FLOAT|UNIT_DOUBLE|NONNEGATIVE_DOUBLE|RUNTIME_DESTINATION|MAX_PATH_BYTES|"
        rb"MAX_NAME_BYTES|PRESENTATION|CATALOG|INTENT|INTERACTION|HOST_DEVICE|"
        rb"EVENT|DEVICE_FN|RASTER_COLOR_INLINE|VALUE_ANNOTATION|SNAPSHOT|REFLECT_(?:ENUM|FIELDS))"
    )
    return re.sub(rb"\b(?:" + decorators + rb")\b(?:" + OPERANDS + rb")?", blank, data)


def signature_start(data, masked, node):
    """Restore decorators before the first grammatical declaration token."""
    offset = node.start_byte
    while offset and masked[offset - 1] in b" \n\r\t":
        offset -= 1
    while offset < node.start_byte and data[offset] in b" \n\r\t":
        offset += 1
    return offset


def native_identifier(node):
    """Resolve a declarator's unqualified identifier without erasing specialization spelling."""
    while node:
        if node.type in {"identifier", "field_identifier", "type_identifier", "namespace_identifier",
                         "operator_name", "destructor_name", "nested_namespace_specifier"}:
            return text(node)
        if node.type == "operator_cast":
            return text(node).split("(")[0].strip()
        child = node.child_by_field_name("declarator") or node.child_by_field_name("name")
        if not child and node.named_children:
            child = node.named_children[0]
        node = child
    return ""


def forward_tag(node):
    """Recognize standalone forwards and opaque tag arguments introduced by type aliases."""
    if node.child_by_field_name("body") or not node.child_by_field_name("name"):
        return False
    parent = node.parent
    if (node.type in {"struct_specifier", "class_specifier", "union_specifier"}
            and node.child_by_field_name("name").type == "type_identifier"
            and parent.type == "type_descriptor" and parent.parent.type == "template_argument_list"):
        # An unqualified elaborated type can introduce a tag in the enclosing
        # scope, including a block scope. A qualified name can only refer to one.
        owner = parent.parent
        while owner and owner.type in {"template_argument_list", "template_type", "type_descriptor",
                                       "qualified_identifier"}:
            owner = owner.parent
        return bool(owner and owner.type == "alias_declaration")
    if parent.type in {"declaration", "field_declaration"}:
        if parent.child_by_field_name("type") != node or parent.children_by_field_name("declarator"):
            return False
    elif parent.type in {"function_definition", "type_definition", "template_instantiation"}:
        return False
    sibling = node.next_sibling
    while sibling and sibling.type == "comment":
        sibling = sibling.next_sibling
    return sibling is not None and sibling.type == ";"
