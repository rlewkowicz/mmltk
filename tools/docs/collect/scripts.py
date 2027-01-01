"""Read named script declarations without executing checkout code."""

import ast
import re
import tokenize
from io import BytesIO

from dma import TAGS
from sources import (Declaration, NativeDeclaration, docs_before, forward_tag, native_identifier, nodes, parser,
                     signature_start, syntax_input, text)


def python_items(file, data):
    """Use token boundaries for annotated and multiline Python signatures."""
    source = data.decode()
    lines = source.splitlines()
    tokens = iter(tokenize.tokenize(BytesIO(data).readline))
    assigned = set()
    stack = [(ast.parse(data, filename=file), "", False)]
    while stack:
        node, owner, local = stack.pop()
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            first = min([node.lineno] + [d.lineno for d in node.decorator_list])
            depth = 0
            for token in tokens:
                if token.start < (node.lineno, node.col_offset):
                    continue
                if token.type == tokenize.OP:
                    if token.string == ":" and depth == 0:
                        break
                    depth += int(token.string in "([{") - int(token.string in ")]}")
            else:
                raise ValueError(f"{file}:{first}: unterminated definition")
            end, column = token.end
            signature = lines[node.lineno - 1:end]
            signature[-1] = signature[-1][:column]
            local = not isinstance(node, ast.ClassDef)
            yield Declaration(file, node.lineno, node.name, "function" if local else "class",
                              "\n".join(signature).strip(), owner,
                              ast.get_docstring(node) or docs_before(lines, first),
                              "private" if node.name.startswith("_") else "public")
            owner += "::" + node.name
        elif not local and isinstance(node, (ast.Assign, ast.AnnAssign, ast.TypeAlias)):
            targets = node.targets if isinstance(node, ast.Assign) else [
                node.name if isinstance(node, ast.TypeAlias) else node.target
            ]
            for target in targets:
                for child in ast.walk(target):
                    if (isinstance(child, ast.Name) and isinstance(child.ctx, ast.Store)
                            and (owner, child.id) not in assigned):
                        assigned.add((owner, child.id))
                        yield Declaration(file, node.lineno, child.id, "binding",
                                          ast.get_source_segment(source, node), owner,
                                          docs_before(lines, node.lineno))
        if isinstance(node, ast.Module):
            owner = file
        stack.extend((item, owner, local) for item in reversed(list(ast.iter_child_nodes(node))))


def syntax(file, data, grammar):
    """Reject any recovered script syntax before treating a tree as authoritative."""
    root = parser(grammar).parse(data).root_node
    if root.has_error:
        node = root
        while child := next((c for c in node.children if c.has_error), None):
            node = child
        raise ValueError(f"{file}:{node.start_point.row + 1}: unsupported {grammar} syntax")
    return root


def script_items(file, data, language):
    """Visit named functions, methods, class fields and nonlocal bindings."""
    lines = data.decode().splitlines()
    seen = set()
    stack = [(syntax(file, data, language.lower()), file, False)]
    while stack:
        node, owner, local = stack.pop()
        kind = node.type
        name = node.child_by_field_name("name")
        binding = kind in {"variable_declarator", "variable_assignment"}
        if kind == "field_definition":
            name = node.child_by_field_name("property")
        if kind in {"assignment_expression", "pair"}:
            name = node.child_by_field_name("left" if kind == "assignment_expression" else "key")
        value = node.child_by_field_name("right" if kind == "assignment_expression" else "value")
        callable_value = value and value.type in {
            "arrow_function", "function_expression", "generator_function"
        }
        function = kind in {"function_definition", "function_declaration",
                            "generator_function_declaration", "method_definition"} or callable_value
        if name and (function or kind in {"class_declaration", "field_definition"} or
                     (binding and not local)):
            declaration = node
            if kind == "variable_declarator" or node.parent.type == "declaration_command":
                declaration = node.parent
            if declaration.parent.type == "export_statement":
                declaration = declaration.parent
            body = (value if callable_value else node).child_by_field_name("body")
            start = declaration.start_point.row + 1
            if binding and language == "Bash":
                # Only a shell name's first assignment declares it.
                if text(name) in seen:
                    continue
                seen.add(text(name))
            signature = data[declaration.start_byte:body.start_byte if body else declaration.end_byte]
            yield Declaration(file, start, text(name), "function" if function else kind,
                              signature.decode().strip(), owner, docs_before(lines, start),
                              "public" if declaration.type == "export_statement" else "internal")
            owner += "::" + text(name)
        local |= function or kind in {"arrow_function", "function_expression", "generator_function"}
        stack.extend((item, owner, local) for item in reversed(node.named_children))


def cmake_commands(file, data):
    """Balance CMake commands outside quoted strings, bracket arguments and comments."""
    source = data.decode()
    # Keep variable references, surrounding literals and escapes in one
    # unquoted argument. A cache key can be assembled from all three.
    lexer = re.compile(r'(?s)#?\[(=*)\[.*?\]\1\]|#[^\n]*|"(?:\\.|[^"\\])*"|[()]|(?:\\.|[^\s()"#\\])+')
    depth, command, args = 0, None, []
    for token in lexer.finditer(source):
        word = token.group()
        if word.startswith("#"):
            continue
        if word == "(":
            depth += 1
        elif word == ")":
            depth -= 1
            if depth == 0 and command:
                line = source.count("\n", 0, command.start()) + 1
                yield line, command.group().lower(), args, source[command.start():token.end()]
                command = None
            if depth < 0:
                raise ValueError(f"{file}: unmatched CMake close")
        elif not depth:
            command, args = token, []
        elif depth == 1:
            args.append(word)
    if depth:
        raise ValueError(f"{file}: unterminated CMake command")


def cmake_items(file, data):
    """Select declarations, including persistent cache entries with multiline values."""
    lines = data.decode().splitlines()
    declared = set()
    for line, kind, args, signature in cmake_commands(file, data):
        if kind == "set" and "CACHE" in args[1:]:
            kind = "cache"
        if kind not in {"function", "macro", "option", "cache"}:
            continue
        if not args:
            raise ValueError(f"{file}:{line}: missing CMake declaration name")
        name = args[0].strip('"')
        if kind in {"option", "cache"}:
            if name in declared:
                continue
            declared.add(name)
        yield Declaration(file, line, name, kind, signature, docs=docs_before(lines, line))


def shader_items(file, data):
    """Read WGSL declarations, balancing attributes, type arguments and bodies."""
    source = data.decode()
    lines = source.splitlines()
    tokens = re.finditer(r"//[^\n]*|/\*[\s\S]*?\*/|\w+|[^\s]", source)
    depth, parens, angle = 0, 0, 0
    start = kind = name = owner = ""
    for token in tokens:
        word = token.group()
        if word.startswith(("//", "/*")):
            continue
        if depth == 0 or depth == 1 and owner:
            start = start or token
            parens += int(word == "(") - int(word == ")")
            angle += int(word == "<") - int(word == ">" and angle > 0)
            if not (parens or angle):
                if word in {"struct", "var", "fn", "alias", "const", "override"}:
                    kind = word
                elif kind and not name and word.isidentifier():
                    name = word
                elif word == ":" and owner:
                    kind, name = "field", previous
                if word in {"{", ";", "}", ","}:
                    if name:
                        line = source.count("\n", 0, start.start()) + 1
                        yield Declaration(file, line, name, kind,
                                          source[start.start():token.start()].strip(),
                                          owner, docs_before(lines, line))
                    if kind == "struct":
                        owner = file + "::" + name
                    start = kind = name = ""
            previous = word
        depth += int(word == "{") - int(word == "}")
        if not depth and word == "}":
            owner = ""
    if depth or parens or angle or kind:
        raise ValueError(f"{file}: incomplete shader declaration")


def declarations(file, data, language):
    """Select a parser by the Git inventory's language, including extensionless tools."""
    if language == "Python":
        return python_items(file, data)
    if language == "CMake":
        return cmake_items(file, data)
    if language == "WGSL":
        return shader_items(file, data)
    return script_items(file, data, language)


def dma_items(file, data, language):
    """Select kernel package declarations directly from the C grammar's named nodes."""
    grammar = "c" if language == "C" else "cpp"
    masked = syntax_input(data)
    root = parser(grammar).parse(masked).root_node
    for node in nodes(grammar, root, "function_definition declaration type_definition "
                      "field_declaration struct_specifier enum_specifier union_specifier enumerator "
                      "preproc_def preproc_function_def"):
        kind = node.type
        if kind in TAGS and not node.child_by_field_name("body") and not forward_tag(node):
            continue
        owner = []
        parent = node.parent
        local = False
        while parent:
            if parent.type == "function_definition":
                owner.append(native_identifier(parent.child_by_field_name("declarator")))
                local = True
            elif parent.type in TAGS:
                owner.append(native_identifier(parent.child_by_field_name("name")))
            parent = parent.parent
        if local and kind == "declaration":
            continue
        begin = signature_start(data, masked, node)
        line = node.start_point.row + 1 - data.count(b"\n", begin, node.start_byte)
        body = node.child_by_field_name("body")
        signature = data[begin:body.start_byte if body else node.end_byte].decode().strip()
        for target in node.children_by_field_name("declarator") or [node.child_by_field_name("name")]:
            name = native_identifier(target)
            if name:
                yield NativeDeclaration(file, line, name, kind, signature,
                                        "::".join(filter(None, [file, *reversed(owner)])),
                                        definition=bool(body))
