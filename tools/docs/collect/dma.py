"""Attach out-of-tree API contracts to unchanged, pinned DMA package sources."""

from collections import defaultdict
from pathlib import Path
import re

from sources import DMA, load_json, nodes, parser, valid_record, valid_text


## Only file-scope C tags can use an include relationship to join an opaque declaration.
TAGS = {"struct_specifier", "union_specifier", "enum_specifier"}
## Pinned files cannot carry local edits. The manifest keys use file, line and name.
COMPANION = Path("website/dma.json")


def include_contexts(files):
    """Identify the package roots under which each C file or header is visible together."""
    paths = {Path(file).resolve(): file for file, language in files.items()
             if language == "C" and file.startswith(DMA)}
    includes = defaultdict(set)
    for path, file in paths.items():
        root = parser("c").parse(path.read_bytes()).root_node
        for directive in nodes("c", root, "preproc_include"):
            scope = directive.parent
            while scope.type.startswith(("preproc_if", "preproc_el")):
                scope = scope.parent
            if scope.type != "translation_unit":
                continue
            name = directive.child_by_field_name("path")
            if name and name.type == "string_literal":
                target = paths.get((path.parent / name.text[1:-1].decode()).resolve())
                if target:
                    includes[file].add(target)
    contexts = defaultdict(set)
    for source in paths.values():
        pending = [source]
        while pending:
            file = pending.pop()
            if source not in contexts[file]:
                contexts[file].add(source)
                pending.extend(includes[file])
    return contexts


def tag_owners(items, files):
    """Join each unqualified forward only to a single definition in a common C inclusion scope."""
    groups = defaultdict(list)
    for item in items:
        if files[item.file] == "C" and item.kind in TAGS and item.owner == item.file:
            groups[item.kind, item.name].append(item)
    contexts = include_contexts(files)
    owners = {}
    for group in groups.values():
        definitions = [item for item in group if item.definition]
        for item in group:
            matches = [body for body in definitions if contexts[item.file] & contexts[body.file]]
            if len(matches) > 1:
                raise ValueError(f"{item.key}: conflicting package tag definitions")
            if matches:
                owners[item.key] = matches[0].key
    return owners


def identity(item, owners):
    """Keep macros, locals and opaque tags separate. C linkage joins only within a module."""
    if item.kind not in {"function_definition", "declaration"} or item.owner != item.file:
        return (owners.get(item.key, item.key),)
    scope = item.file if re.search(r"\bstatic\b", item.signature) else str(Path(item.file).parent)
    function = re.search(r"\b" + re.escape(item.name) + r"\s*\(", item.signature)
    return scope, item.name, "function" if function else "object"


def records(items, files, errors, *, required=False):
    """Resolve one contract per entity while retaining every independently supplied source location."""
    if required and not COMPANION.is_file():
        errors.append(f"{COMPANION}: missing DMA companion")
    companion = load_json(COMPANION) if COMPANION.exists() else {}
    if not isinstance(companion, dict):
        raise ValueError(f"{COMPANION}: expected an object keyed by file:line:name")
    owners = tag_owners(items, files)
    groups = defaultdict(list)
    for item in items:
        groups[identity(item, owners)].append(item)
    for group in groups.values():
        group.sort(key=lambda site: (site.file, site.line, site.name))
        first = min(group, key=lambda site: (
            site.kind in TAGS and not site.definition, not site.file.endswith(".h"), site.line, site.file))
        record = first.symbol(files[first.file])
        contracts = [companion.pop(site.key) for site in group if site.key in companion]
        if len(contracts) > 1:
            errors.append(f"{first.key}: duplicate companion contracts")
        if contracts:
            extra = contracts[0]
            if (not isinstance(extra, dict) or extra.keys() - {"brief", "description", "params", "returns", "links"}
                    or not any(valid_text(extra.get(key)) for key in ("brief", "description"))
                    or not valid_record(record | extra)):
                raise ValueError(f"{first.key}: invalid companion documentation")
            record.update(extra)
        if len(group) > 1:
            if sum(site.kind == "function_definition" or site.kind == "declaration" and "=" in site.signature
                   for site in group) > 1:
                errors.append(f"{first.key}: conflicting package definitions")
            record["origins"] = []
            for site in group:
                origin = site.symbol(files[site.file])
                fields = "file line signature name kind language qualified access".split()
                record["origins"].append({key: origin[key] for key in fields})
        yield record, group
    errors.extend(f"{COMPANION}: stale companion {key}" for key in companion)
