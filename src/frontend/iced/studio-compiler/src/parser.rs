use crate::diagnostic::{Result, Span};
use crate::reader::syntax::{Content, Markup};
pub use crate::reader::syntax::{Cursor, MAX_DEPTH, identifier};
use std::collections::BTreeSet;

const MAX_EXPR_PARTS: usize = 256;

#[derive(Clone, Debug, PartialEq)]
pub enum Term {
    Text(String),
    Bool(bool),
    Number(String),
    None,
    Path(Vec<String>),
    Call(Vec<String>, Vec<Expr>),
    Unary(&'static str, Box<Expr>),
    Binary(&'static str, Box<Expr>, Box<Expr>),
    If(Box<Expr>, Box<Expr>, Box<Expr>),
    Match(Box<Expr>, Vec<(Vec<String>, Expr)>),
}

#[derive(Clone, Debug, PartialEq)]
pub struct Expr {
    pub at: Span,
    pub term: Term,
}

impl Expr {
    pub fn literal(&self) -> Result<&str> {
        match &self.term {
            Term::Text(s) => Ok(s),
            _ => Err(self.at.error("expected a quoted literal")),
        }
    }
}

pub type Node = Markup<Expr>;

impl Content for Expr {
    fn text(at: Span, value: String) -> Self {
        Self {
            at,
            term: Term::Text(value),
        }
    }
    fn substitution(cursor: &mut Cursor<'_>) -> Result<Self> {
        cursor.braced()
    }
}

impl Node {
    pub fn literal(&self, attr: &str) -> Result<&str> {
        self.need(attr)?.literal()
    }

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

    pub fn slot_name(&self) -> Result<&str> {
        Ok(self
            .get("name")
            .map(Expr::literal)
            .transpose()?
            .unwrap_or("default"))
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Authority {
    Workflow,
    Page,
    Global,
}

#[derive(Debug)]
pub enum Binding {
    Input {
        ty: String,
        authority: Authority,
    },
    Prop(String, Option<Expr>),
    State {
        retained: bool,
        ty: String,
        value: Expr,
    },
    Derive(Expr),
    Slot {
        optional: bool,
    },
    Event {
        optional: bool,
        params: Params,
    },
}

#[derive(Debug)]
pub struct Declaration {
    pub at: Span,
    pub end: Span,
    pub name: String,
    pub binding: Binding,
}

pub type Params = Vec<(String, String)>;

#[derive(Debug)]
pub enum Statement {
    Assign(String, Expr),
    If(Expr, Vec<Statement>, Vec<Statement>),
    Dispatch(Expr),
    Emit(Expr),
    Invoke(Expr),
    Edit(Span, Vec<(Vec<String>, Expr)>),
}

#[derive(Debug)]
pub struct Action {
    pub at: Span,
    pub name: String,
    pub params: Params,
    pub body: Vec<Statement>,
}

#[derive(Debug)]
pub struct MenuItem {
    pub at: Span,
    pub command: String,
    pub label: String,
}

#[derive(Default, Debug)]
pub struct Template {
    pub imports: Vec<Node>,
    pub declarations: Vec<Declaration>,
    pub actions: Vec<Action>,
    pub routes: Vec<Node>,
    pub menu: Vec<MenuItem>,
    pub children: Vec<Node>,
    pub styles: Vec<(Span, String)>,
}

impl Template {
    pub fn binding(&self, name: &str) -> Option<&Binding> {
        self.declarations
            .iter()
            .find(|d| d.name == name)
            .map(|d| &d.binding)
    }

    pub fn action(&self, name: &str) -> Option<&Action> {
        self.actions.iter().find(|a| a.name == name)
    }
}

impl Cursor<'_> {
    fn ident(&mut self) -> Result<String> {
        self.word(false)
    }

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

    fn expr(&mut self) -> Result<Expr> {
        self.expr_parts = 0;
        self.expression(0, 0)
    }

    fn braced(&mut self) -> Result<Expr> {
        self.expect("{")?;
        let exp = self.expr()?;
        self.expect("}")?;
        Ok(exp)
    }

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
