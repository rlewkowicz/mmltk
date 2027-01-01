use crate::diagnostic::{Result, Span};
use crate::reader::syntax::{Content, Markup};
pub use crate::reader::syntax::{Cursor, MAX_DEPTH, identifier};
use std::collections::BTreeSet;

/// Upper bound on parser parts across all branches of a single expression.
const MAX_EXPR_PARTS: usize = 256;

/// Unevaluated Studio operation with owned operands for subsequent type checking.
#[derive(Clone, Debug, PartialEq)]
pub enum Term {
    /// Decoded quoted string or literal markup text preserved as written.
    Text(
        /// Display text before any runtime formatting.
        String,
    ),
    /// A constant truth value.
    Bool(
        /// The exact value of the source token.
        bool,
    ),
    /// An integer or finite decimal awaiting type selection.
    Number(
        /// Original digits, preserving integer precision.
        String,
    ),
    /// Explicit absence of an optional value.
    None,
    /// A possibly qualified reference resolved in the surrounding scope.
    Path(
        /// Ordered root and field segments, including quoted field names.
        Vec<String>,
    ),
    /// Application of a named operation to positional arguments.
    Call(
        /// Qualified callee name in source order.
        Vec<String>,
        /// Unevaluated arguments in calling order.
        Vec<Expr>,
    ),
    /// An operation applied to a single operand.
    Unary(
        /// Static operator spelling recognized by the parser.
        &'static str,
        /// Expression to which the prefix applies.
        Box<Expr>,
    ),
    /// Two operands grouped according to operator precedence.
    Binary(
        /// Operator token used for type checking and emission.
        &'static str,
        /// Operand preceding the infix operator.
        Box<Expr>,
        /// Operand following the infix operator.
        Box<Expr>,
    ),
    /// A conditional with a value for either outcome.
    If(
        /// Predicate selecting the result branch.
        Box<Expr>,
        /// Expression selected when the predicate holds.
        Box<Expr>,
        /// Expression selected when the predicate fails.
        Box<Expr>,
    ),
    /// Selection by pattern over a single subject.
    Match(
        /// Expression whose value selects the matching arm.
        Box<Expr>,
        /// Ordered pattern paths paired with their result expressions.
        Vec<(Vec<String>, Expr)>,
    ),
}

/// Syntax tree rooted at a diagnostic location.
#[derive(Clone, Debug, PartialEq)]
pub struct Expr {
    /// Start of the expression in its originating document.
    pub at: Span,
    /// Root operation before binding and type resolution.
    pub term: Term,
}

impl Expr {
    /// Borrow a quoted value or report the nonliteral expression at its source.
    pub fn literal(&self) -> Result<&str> {
        match &self.term {
            Term::Text(s) => Ok(s),
            _ => Err(self.at.error("expected a quoted literal")),
        }
    }
}

/// Markup whose attribute and substitution values carry Studio expressions.
pub type Node = Markup<Expr>;

impl Content for Expr {
    /// Wrap a parsed text fragment with its source location.
    fn text(at: Span, value: String) -> Self {
        Self {
            at,
            term: Term::Text(value),
        }
    }
    /// Read one complete brace-delimited expression from the markup cursor.
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self> {
        cursor.braced()
    }
}

impl Node {
    /// Require the named attribute and borrow its quoted value.
    pub fn literal(&self, attr: &str) -> Result<&str> {
        self.need(attr)?.literal()
    }

    /// Reject the first attribute outside the supplied vocabulary at its value span.
    pub fn only(&self, allowed: &[&str]) -> Result<()> {
        for (name, expr) in &self.attrs {
            if !allowed.contains(&name.as_str()) {
                return Err(expr
                    .at
                    .error(format!("unknown attribute '{name}' on <{}>", self.tag)));
            }
        }
        Ok(())
    }

    /// Read the literal slot name, using default for an unnamed slot.
    pub fn slot_name(&self) -> Result<&str> {
        Ok(self
            .get("name")
            .map(Expr::literal)
            .transpose()?
            .unwrap_or("default"))
    }
}

/// Scope supplying the value of a declared input.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Authority {
    /// Read from the active workflow.
    Workflow,
    /// Resolve the input against the current page.
    Page,
    /// Use an application-wide input shared across pages.
    Global,
}

/// Storage or caller obligation introduced by a template declaration.
#[derive(Debug)]
pub enum Binding {
    /// A typed value supplied by a host scope.
    Input {
        /// Declared type name checked against the host binding.
        ty: String,
        /// Scope responsible for supplying the input.
        authority: Authority,
    },
    /// A caller-supplied component property with an optional fallback.
    Prop(
        /// Expected property type, with an optional action normalized to OptionAction.
        String,
        /// Fallback expression when the caller omits the property.
        Option<Expr>,
    ),
    /// Locally mutable storage initialized from a typed expression.
    State {
        /// Preserve the field through unmounts while its owning state lives. Dynamic lists reject
        /// retained state.
        retained: bool,
        /// Declared storage type used to validate writes.
        ty: String,
        /// Expression establishing the initial state.
        value: Expr,
    },
    /// A computed binding evaluated from other values.
    Derive(
        /// Expression defining the binding's dependencies.
        Expr,
    ),
    /// An insertion point for caller-provided content.
    Slot {
        /// Whether the caller may leave this slot empty.
        optional: bool,
    },
    /// A callback the caller can handle when the component emits an event.
    Event {
        /// Whether an instance may omit this handler.
        optional: bool,
        /// Ordered payload names and types expected by the handler.
        params: Params,
    },
}

/// Named binding with the source range needed for diagnostics and rewriting.
#[derive(Debug)]
pub struct Declaration {
    /// First token of the declaration.
    pub at: Span,
    /// Exclusive end of the binding, excluding trailing whitespace consumed by lookahead.
    pub end: Span,
    /// Local identifier visible to the template.
    pub name: String,
    /// Value source or caller requirement for this name.
    pub binding: Binding,
}

/// Ordered parameter names paired with declared Studio types.
pub type Params = Vec<(String, String)>;

/// One action step before validation of effects and control flow.
#[derive(Debug)]
pub enum Statement {
    /// Write a new value to a state binding.
    Assign(
        /// Name of the destination binding.
        String,
        /// Value expression evaluated for this write.
        Expr,
    ),
    /// Execute a block selected by a predicate.
    If(
        /// Expression tested before entering either block.
        Expr,
        /// Steps for a true predicate.
        Vec<Statement>,
        /// Steps for a false predicate, empty when else is omitted.
        Vec<Statement>,
    ),
    /// Request a host command from the action.
    Dispatch(
        /// Command expression to validate against available dispatch targets.
        Expr,
    ),
    /// Notify an event handler provided by the caller.
    Emit(
        /// Invocation carrying the outgoing event and its arguments.
        Expr,
    ),
    /// Call another action from this body.
    Invoke(
        /// Invocation to resolve in the action scope.
        Expr,
    ),
    /// Group distinct field updates for immediate delivery.
    Edit(
        /// Location to report an invalid edit group.
        Span,
        /// Nonempty list of unique field paths and replacement expressions in source order.
        Vec<(Vec<String>, Expr)>,
    ),
}

/// Named sequence of effects callable by a template.
#[derive(Debug)]
pub struct Action {
    /// Source location used for action diagnostics.
    pub at: Span,
    /// Local name used at invocation sites.
    pub name: String,
    /// Ordered arguments available while checking the body.
    pub params: Params,
    /// Steps in execution order, including nested branches.
    pub body: Vec<Statement>,
}

/// Command and display copy for one menu entry.
#[derive(Debug)]
pub struct MenuItem {
    /// Location for diagnosing an invalid entry.
    pub at: Span,
    /// Command identifier activated by selecting the entry.
    pub command: String,
    /// Caption shown in the menu.
    pub label: String,
}

/// Parsed document separated into declarations, navigation, content and styles.
#[derive(Default, Debug)]
pub struct Template {
    /// Import nodes awaiting path and alias resolution.
    pub imports: Vec<Node>,
    /// Bindings available to this component.
    pub declarations: Vec<Declaration>,
    /// Callable bodies in document order.
    pub actions: Vec<Action>,
    /// Route markup awaiting validation against the host.
    pub routes: Vec<Node>,
    /// Commands in display order.
    pub menu: Vec<MenuItem>,
    /// Root content nodes in authoring order.
    pub children: Vec<Node>,
    /// Style fragments paired with their original diagnostic positions.
    pub styles: Vec<(Span, String)>,
}

impl Template {
    /// Borrow the first matching declaration's binding, if present.
    pub fn binding(&self, name: &str) -> Option<&Binding> {
        self.declarations
            .iter()
            .find(|d| d.name == name)
            .map(|d| &d.binding)
    }

    /// Find a locally declared action by exact name.
    pub fn action(&self, name: &str) -> Option<&Action> {
        self.actions.iter().find(|a| a.name == name)
    }
}

impl Cursor<'_> {
    /// Read an identifier using the language's ordinary word rules.
    fn ident(&mut self) -> Result<String> {
        self.word(false)
    }

    /// Extend a name with bounded dotted segments, rejecting empty quoted fields.
    fn path(&mut self, head: String) -> Result<Vec<String>> {
        let mut path = vec![head];
        while self.eat(".") {
            if path.len() >= MAX_DEPTH {
                return Err(self.at.error("path segment limit exceeded"));
            }
            self.space();
            if self.rest.starts_with('"') {
                let part = self.string()?;
                if part.is_empty() {
                    return Err(self.at.error("empty field segment"));
                }
                path.push(part);
            } else {
                path.push(self.ident()?);
            }
        }
        Ok(path)
    }

    /// Consume comma-separated arguments through the closing parenthesis, allowing an empty list.
    fn args(&mut self, depth: usize) -> Result<Vec<Expr>> {
        let mut args = Vec::new();
        if !self.eat(")") {
            loop {
                args.push(self.expression(0, depth + 1)?);
                if self.eat(")") {
                    break;
                }
                self.expect(",")?;
            }
        }
        Ok(args)
    }

    /// Preserve the spelling of a finite decimal or an integer fitting an unsigned 64-bit value.
    fn number(&mut self) -> Result<Term> {
        let n = self.rest.bytes().take_while(u8::is_ascii_digit).count();
        let whole = self.advance(n);
        if self.take(".") {
            let n = self.rest.bytes().take_while(u8::is_ascii_digit).count();
            let number = format!("{whole}.{}", self.advance(n));
            if n == 0 || !number.parse::<f64>().is_ok_and(f64::is_finite) {
                return Err(self.at.error("expected a finite decimal"));
            }
            Ok(Term::Number(number))
        } else if whole.parse::<u64>().is_err() {
            Err(self
                .at
                .error("integer exceeds the exact unsigned 64-bit range"))
        } else {
            Ok(Term::Number(whole.into()))
        }
    }

    /// Parse a leading operand before consuming infix operators.
    fn primary(&mut self, depth: usize) -> Result<Term> {
        if self.take("!") {
            return Ok(Term::Unary("!", Box::new(self.expression(9, depth + 1)?)));
        }
        if self.take("-") {
            return Ok(Term::Unary("-", Box::new(self.expression(9, depth + 1)?)));
        }
        if self.take("(") {
            let value = self.expression(0, depth + 1)?;
            self.expect(")")?;
            return Ok(value.term);
        }
        if self.rest.starts_with('"') {
            return Ok(Term::Text(self.string()?));
        }
        if self.rest.as_bytes().first().is_some_and(u8::is_ascii_digit) {
            return self.number();
        }
        let head = if self.take("$event") {
            "$event".into()
        } else {
            self.ident()?
        };
        match head.as_str() {
            "true" | "false" => Ok(Term::Bool(head == "true")),
            "none" => Ok(Term::None),
            "match" => {
                let target = self.expression(0, depth + 1)?;
                self.expect("{")?;
                let mut cases = Vec::new();
                let mut seen = BTreeSet::new();
                loop {
                    let name = self.ident()?;
                    let pattern = self.path(name)?;
                    if !pattern.iter().all(|part| identifier(part)) {
                        return Err(self.at.error("invalid match pattern"));
                    }
                    if !seen.insert(pattern.clone()) {
                        return Err(self.at.error("duplicate match case"));
                    }
                    self.expect("=>")?;
                    cases.push((pattern, self.expression(0, depth + 1)?));
                    if self.eat("}") {
                        break;
                    }
                    self.expect(",")?;
                    if self.eat("}") {
                        break;
                    }
                }
                Ok(Term::Match(Box::new(target), cases))
            }
            _ => {
                let path = self.path(head)?;
                if self.eat("(") {
                    Ok(Term::Call(path, self.args(depth)?))
                } else {
                    Ok(Term::Path(path))
                }
            }
        }
    }

    /// Parse at or above the precedence floor, stopping at closing markup. Limit nesting to 64 and
    /// expression parts to 256.
    fn expression(&mut self, min: u8, depth: usize) -> Result<Expr> {
        self.space();
        self.expr_parts += 1;
        if depth > MAX_DEPTH || self.expr_parts > MAX_EXPR_PARTS {
            return Err(self.at.error("expression nesting or size limit exceeded"));
        }
        let at = self.at.clone();
        let mut left = Expr {
            at: at.clone(),
            term: self.primary(depth)?,
        };
        /// Infix token order and binding strengths, with longer comparisons tested first.
        const OPS: &[(&str, u8)] = &[
            ("??", 2),
            ("||", 3),
            ("&&", 4),
            ("==", 5),
            ("!=", 5),
            ("<=", 6),
            (">=", 6),
            ("<", 6),
            (">", 6),
            ("+", 7),
            ("-", 7),
            ("*", 8),
            ("/", 8),
            ("%", 8),
        ];
        loop {
            self.space();
            if self.rest.starts_with("</") {
                break;
            }
            if let Some(&(op, precedence)) = OPS.iter().find(|(op, _)| self.rest.starts_with(op)) {
                if precedence < min {
                    break;
                }
                self.advance(op.len());
                let right = self.expression(precedence + u8::from(op != "??"), depth + 1)?;
                left = Expr {
                    at: at.clone(),
                    term: Term::Binary(op, Box::new(left), Box::new(right)),
                };
            } else if min <= 1 && self.take("?") {
                let yes = self.expression(0, depth + 1)?;
                self.expect(":")?;
                let no = self.expression(0, depth + 1)?;
                left = Expr {
                    at: at.clone(),
                    term: Term::If(Box::new(left), Box::new(yes), Box::new(no)),
                };
            } else {
                break;
            }
        }
        Ok(left)
    }

    /// Reset the part budget and parse a full expression at the lowest precedence.
    fn expr(&mut self) -> Result<Expr> {
        self.expr_parts = 0;
        self.expression(0, 0)
    }

    /// Require matching braces around one expression.
    fn braced(&mut self) -> Result<Expr> {
        self.expect("{")?;
        let exp = self.expr()?;
        self.expect("}")?;
        Ok(exp)
    }

    /// Read typed parameters in order and reject repeated names.
    fn params(&mut self) -> Result<Params> {
        self.expect("(")?;
        let mut params = Vec::new();
        let mut names = BTreeSet::new();
        if !self.eat(")") {
            loop {
                let name = self.ident()?;
                if !names.insert(name.clone()) {
                    return Err(self.at.error("duplicate parameter"));
                }
                self.expect(":")?;
                params.push((name, self.ident()?));
                if self.eat(")") {
                    break;
                }
                self.expect(",")?;
            }
        }
        Ok(params)
    }

    /// Parse one named binding and retain the source range of the complete declaration.
    fn declaration(&mut self) -> Result<Declaration> {
        let at = self.at.clone();
        let source = self.rest;
        let kind = self.ident()?;
        let mut name = self.ident()?;
        let retained = kind == "state" && name == "retained";
        if retained {
            name = self.ident()?;
        }
        let binding = match kind.as_str() {
            "slot" => Binding::Slot {
                optional: self.eat("?"),
            },
            "event" => Binding::Event {
                optional: self.eat("?"),
                params: self.params()?,
            },
            "derive" => {
                self.expect("=")?;
                Binding::Derive(self.expr()?)
            }
            "input" | "global" | "page" | "state" | "prop" => {
                self.expect(":")?;
                if kind == "prop" && self.eat("[") {
                    let item = self.ident()?;
                    self.expect("]")?;
                    Binding::Prop(format!("[{item}]"), None)
                } else {
                    let ty = self.ident()?;
                    match kind.as_str() {
                        "input" | "global" | "page" => Binding::Input {
                            ty,
                            authority: match kind.as_str() {
                                "page" => Authority::Page,
                                "global" => Authority::Global,
                                _ => Authority::Workflow,
                            },
                        },
                        "prop" if ty == "Action" && self.eat("?") => {
                            Binding::Prop("OptionAction".into(), None)
                        }
                        "prop" => {
                            Binding::Prop(ty, self.eat("=").then(|| self.expr()).transpose()?)
                        }
                        _ => {
                            self.expect("=")?;
                            Binding::State {
                                retained,
                                ty,
                                value: self.expr()?,
                            }
                        }
                    }
                }
            }
            _ => return Err(at.error(format!("unknown binding '{kind}'"))),
        };
        self.eat(";");
        // Expression and optional-token lookahead can consume trailing indentation.
        let text = source[..source.len() - self.rest.len()].trim_end();
        let mut cursor = Cursor::new(at.clone(), text);
        cursor.advance(text.len());
        Ok(Declaration {
            at,
            end: cursor.at,
            name,
            binding,
        })
    }

    /// Parse a braced action body, enforcing the nesting limit on conditional branches.
    fn statements(&mut self, depth: usize) -> Result<Vec<Statement>> {
        if depth > MAX_DEPTH {
            return Err(self.at.error("action nesting limit exceeded"));
        }
        self.expect("{")?;
        let mut body = Vec::new();
        while !self.eat("}") {
            let at = self.at.clone();
            let head = self.ident()?;
            body.push(match head.as_str() {
                "if" => {
                    let cond = self.expr()?;
                    let yes = self.statements(depth + 1)?;
                    let no = if self.eat("else") {
                        self.statements(depth + 1)?
                    } else {
                        Vec::new()
                    };
                    Statement::If(cond, yes, no)
                }
                "dispatch" => Statement::Dispatch(self.expr()?),
                "emit" => Statement::Emit(self.expr()?),
                "edit" => {
                    self.expect("immediate")?;
                    self.expect("{")?;
                    let mut changes = Vec::new();
                    let mut fields = BTreeSet::new();
                    while !self.eat("}") {
                        let name = self.ident()?;
                        let path = self.path(name)?;
                        if !fields.insert(path.clone()) {
                            return Err(at.error("duplicate edited field"));
                        }
                        self.expect("=")?;
                        changes.push((path, self.expr()?));
                        self.eat(";");
                    }
                    if changes.is_empty() {
                        return Err(at.error("empty edit"));
                    }
                    Statement::Edit(at, changes)
                }
                _ if self.eat("=") => Statement::Assign(head, self.expr()?),
                _ => {
                    self.expect("(")?;
                    self.expr_parts = 0;
                    Statement::Invoke(Expr {
                        at,
                        term: Term::Call(vec![head], self.args(0)?),
                    })
                }
            });
            self.eat(";");
        }
        Ok(body)
    }

    /// Read a named action with its parameters and statement block.
    fn action(&mut self) -> Result<Action> {
        let at = self.at.clone();
        if self.ident()? != "action" {
            return Err(at.error("expected action declaration"));
        }
        let name = self.ident()?;
        let params = self.params()?;
        let body = self.statements(0)?;
        Ok(Action {
            at,
            name,
            params,
            body,
        })
    }

    /// Require at least one button, unique uppercase-initial command identifiers other than Self
    /// and nonblank literal captions.
    fn menu(&mut self) -> Result<Vec<MenuItem>> {
        let mut items = Vec::new();
        let mut commands = BTreeSet::new();
        for node in self.children::<Expr>("menu", 0)? {
            node.only(&["command"])?;
            let [caption] = node.children.as_slice() else {
                return Err(node
                    .at
                    .error("expected a menu button with a literal caption"));
            };
            if node.tag != "button" || caption.tag != "#text" {
                return Err(node
                    .at
                    .error("expected a menu button with a literal caption"));
            }
            let command = node.literal("command")?;
            let label = caption.literal("value")?;
            if !identifier(command)
                || !command.as_bytes()[0].is_ascii_uppercase()
                || command == "Self"
            {
                return Err(node.at.error("expected an upper camel case menu command"));
            }
            if !commands.insert(command.to_owned()) {
                return Err(node.at.error("duplicate menu command"));
            }
            if label.trim().is_empty() {
                return Err(caption.at.error("empty menu caption"));
            }
            items.push(MenuItem {
                at: node.at.clone(),
                command: command.to_owned(),
                label: label.to_owned(),
            });
        }
        if items.is_empty() {
            return Err(self.at.error("empty <menu>"));
        }
        Ok(items)
    }

    /// Require a template, self-closing imports, distinct section names and unique binding and
    /// action names. Reject an empty routes section.
    pub fn template(mut self) -> Result<Template> {
        let mut result = Template::default();
        let mut blocks = BTreeSet::new();
        let mut symbols = BTreeSet::new();
        self.space();
        while !self.rest.is_empty() {
            if self.html_comment()? {
                self.space();
                continue;
            }
            let (node, empty) = self.opening::<Expr>()?;
            let tag = node.tag.as_str();
            if tag == "use" {
                if !empty {
                    return Err(node.at.error("expected a self-closing import"));
                }
                result.imports.push(node);
                self.space();
                continue;
            }
            node.only(&[])?;
            if empty || !blocks.insert(node.tag.clone()) {
                return Err(node.at.error(format!("empty or duplicate <{tag}> block")));
            }
            match tag {
                "template" => result.children = self.children(tag, 0)?,
                "routes" => result.routes = self.children(tag, 0)?,
                "menu" => result.menu = self.menu()?,
                "style" => {
                    let at = self.at.clone();
                    result.styles.push((at, self.until("</style>")?.into()));
                }
                "controller" | "bindings" => {
                    self.controller = tag == "controller";
                    self.space();
                    while !self.rest.starts_with("</") {
                        let at = self.at.clone();
                        let name = if self.controller {
                            let action = self.action()?;
                            let name = action.name.clone();
                            result.actions.push(action);
                            name
                        } else {
                            let declaration = self.declaration()?;
                            let name = declaration.name.clone();
                            result.declarations.push(declaration);
                            name
                        };
                        if !symbols.insert(name.clone()) {
                            return Err(at.error(format!("duplicate declaration '{name}'")));
                        }
                        self.space();
                    }
                    self.controller = false;
                    self.close(tag)?;
                }
                _ => return Err(node.at.error(format!("unsupported block <{tag}>"))),
            }
            self.space();
        }
        if !blocks.contains("template") {
            return Err(self.at.error("missing <template>"));
        }
        if blocks.contains("routes") && result.routes.is_empty() {
            return Err(self.at.error("empty <routes>"));
        }
        Ok(result)
    }
}
