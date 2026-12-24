use crate::diagnostic::{Result, Span};
use crate::parser::{Authority, Expr, Term, identifier};
use std::collections::BTreeMap;

/// Accept only single-value enum constructors for typed values and events.
/// The pattern also requires rustc to resolve a variant, so an associated
/// function with the same call shape cannot become an author expression.
pub struct Constructor<'a> {
    pub ty: &'a str,
    variant: &'a str,
    pub argument: &'a Expr,
}

impl<'a> Constructor<'a> {
    pub fn parse(expr: &'a Expr) -> Option<Self> {
        let Term::Call(path, args) = &expr.term else {
            return None;
        };
        let ([ty, variant], [argument]) = (path.as_slice(), args.as_slice()) else {
            return None;
        };
        if !path
            .iter()
            .all(|part| identifier(part) && part.starts_with(char::is_uppercase))
        {
            return None;
        }
        Some(Self {
            ty,
            variant,
            argument,
        })
    }

    pub fn construct(&self, value: &str) -> String {
        let ty = self.ty;
        let variant = self.variant;
        format!(
            "{{ const _: fn(&{ty}) = |v| {{ let _ = matches!(v, {ty}::{variant}(_)); }}; {ty}::{variant}({value}) }}"
        )
    }
}

pub type Names = BTreeMap<String, Value>;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Native,
    Bool,
    Text,
    Number,
    Field,
}

/// Inputs exist only during view construction. Local state and message
/// arguments must be read when the event is delivered.
#[derive(Clone, Copy, Debug, Default)]
pub struct Reads {
    pub view: bool,
    pub event: bool,
    /// The innermost list required to materialize a borrowed projection.
    pub row: usize,
}

impl Reads {
    pub const VIEW: Self = Self {
        row: 0,
        view: true,
        event: false,
    };
    pub const EVENT: Self = Self {
        row: 0,
        view: false,
        event: true,
    };
}

#[derive(Clone, Debug)]
pub struct Value {
    pub reads: Reads,
    pub code: String,
    pub kind: Kind,
    pub projection: Option<Projection>,
}

/// Preserve static facts across props and lexical aliases. Workflow membership
/// belongs to the capability and the feature universe to the native declaration.
#[derive(Clone, Debug)]
pub enum Projection {
    Constant(bool),
    Scoped,
    Owner(Workflows),
    Workflow(Workflows),
    Predicate(String, String, bool),
}

#[derive(Clone, Debug)]
pub struct Workflows {
    origin: String,
    owner: String,
    guards: Vec<(String, bool)>,
}

impl Workflows {
    fn supports(&self) -> String {
        let mut supports = format!("{}::supports(feature)", self.owner);
        for (feature, equal) in &self.guards {
            let op = if *equal { "" } else { "!" };
            supports.push_str(&format!(" && {op}matches!(feature, {feature})"));
        }
        supports
    }

    fn verify(check: &str, error: &str) -> String {
        format!(
            "const _: () = {{ let values = crate::generated::FEATURE_ID_VALUES; let mut index = 0; \
             while index < values.len() {{ let feature = values[index]; \
             assert!({check}, {error:?}); index += 1; }} }};"
        )
    }

    /// A page projects only roles it owns. Named operations may have
    /// narrower permissions than the default invocation of that role.
    pub fn authorize(&self, operation: &str, page: Option<&str>) -> String {
        let mut check = String::new();
        if operation == "invoke" && page.is_none() {
            return format!("const _: fn(FeatureId) -> bool = {}::supports;", self.owner);
        }
        if let Some(feature) = page {
            check = format!(
                "const {{ assert!({}::supports(FeatureId::{feature}), \"owner unavailable on this page\"); }};",
                self.owner
            );
        }
        if operation != "invoke" {
            let mut scope = self.supports();
            if let Some(feature) = page {
                scope.push_str(&format!(" && matches!(feature, FeatureId::{feature})"));
            }
            check.push_str(&Self::verify(
                &format!(
                    "!({scope}) || {}::supports_{}(feature)",
                    self.owner,
                    snake(operation)
                ),
                "operation outside owner workflow scope",
            ));
        }
        check
    }
}

pub struct Patterns {
    pub cases: Vec<String>,
    pub check: String,
    pub fallback: &'static str,
}

pub fn narrow(names: &mut Names, test: &Expr, positive: bool) {
    match &test.term {
        Term::Unary("!", condition) => return narrow(names, condition, !positive),
        Term::Binary(op, left, right)
            if (*op == "&&" && positive) || (*op == "||" && !positive) =>
        {
            narrow(names, left, positive);
            narrow(names, right, positive);
            return;
        }
        _ => {}
    }
    if let Ok(value) = expression(test, names)
        && let Some(Projection::Predicate(origin, feature, equal)) = value.projection
    {
        restrict(names, &origin, &feature, equal == positive);
    }
}

fn restrict(names: &mut Names, origin: &str, feature: &str, equal: bool) {
    for value in names.values_mut() {
        if let Some(Projection::Owner(scope) | Projection::Workflow(scope)) = &mut value.projection
            && scope.origin == origin
        {
            scope.guards.push((feature.to_owned(), equal));
        }
    }
}

impl Value {
    pub fn known_bool(&self) -> Option<bool> {
        match self.projection {
            Some(Projection::Constant(value)) => Some(value),
            _ => None,
        }
    }

    pub fn narrow_case(&self, names: &mut Names, pattern: &str) {
        if let Some(Projection::Workflow(scope)) = &self.projection {
            restrict(names, &scope.origin, pattern, true);
        }
    }

    pub fn native(code: impl Into<String>) -> Self {
        Self {
            reads: Reads::default(),
            code: code.into(),
            kind: Kind::Native,
            projection: None,
        }
    }

    pub fn input(code: impl Into<String>) -> Self {
        Self {
            reads: Reads::VIEW,
            ..Self::native(code)
        }
    }

    pub fn capability(&mut self, ty: &str, authority: Authority) {
        if authority != Authority::Workflow {
            self.projection = Some(Projection::Scoped);
        } else if !matches!(self.projection, Some(Projection::Owner(_))) {
            self.projection = Some(Projection::Owner(Workflows {
                origin: self.code.clone(),
                owner: ty.to_owned(),
                guards: Vec::new(),
            }));
        }
    }

    pub fn patterns(&self, cases: &[Vec<String>], at: &Span) -> Result<Patterns> {
        let optional = cases.iter().any(|case| case == &["none"]);
        let mut compiled = Vec::new();
        let scope = if let Some(Projection::Workflow(scope)) = &self.projection {
            Some(scope)
        } else {
            None
        };
        for case in cases {
            let pattern = if scope.is_some() {
                let feature = match case.as_slice() {
                    [feature] => feature,
                    [ty, feature] if ty == "FeatureId" => feature,
                    _ => return Err(at.error("expected FeatureId case")),
                };
                if !feature.starts_with(char::is_uppercase) {
                    return Err(at.error("expected FeatureId case"));
                }
                format!("FeatureId::{feature}")
            } else {
                if !matches!(case.as_slice(), [literal] if matches!(literal.as_str(), "none" | "true" | "false"))
                    && !case
                        .iter()
                        .all(|part| identifier(part) && part.starts_with(char::is_uppercase))
                {
                    return Err(at.error("expected an enum or boolean case"));
                }
                render_case(case, optional)
            };
            if compiled.contains(&pattern) {
                return Err(at.error("duplicate match case"));
            }
            compiled.push(pattern);
        }
        let mut check = String::new();
        let mut fallback = "";
        if let Some(scope) = scope {
            let all = compiled.join(" | ");
            check = Workflows::verify(
                &format!("({}) == matches!(feature, {all})", scope.supports()),
                "incomplete or unauthorized workflow match",
            );
            fallback = "#[allow(unreachable_patterns)] _ => unreachable!(\"workflow outside owner scope\"),";
        }
        Ok(Patterns {
            cases: compiled,
            check,
            fallback,
        })
    }

    pub fn check(&self, kind: Kind, expr: &Expr) -> Result<()> {
        if self.kind != Kind::Native && kind != Kind::Native && self.kind != kind {
            return Err(expr
                .at
                .error(format!("expected {kind:?}, found {:?}", self.kind)));
        }
        Ok(())
    }
}

pub fn snake(name: &str) -> String {
    let mut result = String::new();
    for ch in name.chars() {
        if ch.is_ascii_uppercase() && !result.is_empty() {
            result.push('_');
        }
        result.push(ch.to_ascii_lowercase());
    }
    result
}

pub fn scalar(name: &str) -> Kind {
    match name {
        "Text" | "Id" => Kind::Text,
        "Bool" => Kind::Bool,
        "U8" | "U16" | "U32" | "U64" | "Usize" | "I8" | "I16" | "I32" | "I64" | "F32" | "F64" => {
            Kind::Number
        }
        _ => Kind::Native,
    }
}

fn unify(yes: &Value, no: &Value, expr: &Expr) -> Result<Kind> {
    no.check(yes.kind, expr)?;
    Ok(if yes.kind == Kind::Native {
        no.kind
    } else {
        yes.kind
    })
}

/// Mirrors the native generator's injective segment rule. Author text that is
/// not a canonical ASCII identifier never appears verbatim as Rust syntax.
fn field_segment(name: &str) -> String {
    if identifier(name)
        || (name.starts_with('_') && name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_'))
    {
        format!("field_{name}")
    } else {
        let encoded: String = name.bytes().map(|b| format!("{b:02x}")).collect();
        format!("bytes_{encoded}")
    }
}

pub fn field(expr: &Expr, names: &Names) -> Result<Value> {
    let Term::Path(path) = &expr.term else {
        return Err(expr.at.error("expected a field path"));
    };
    let root = names
        .get(&path[0])
        .ok_or_else(|| expr.at.error("unknown field owner"))?;
    if path.len() == 1 && root.kind == Kind::Field {
        return Ok(root.clone());
    }
    if path.len() < 2
        || !matches!(
            root.projection,
            Some(Projection::Owner(_) | Projection::Scoped)
        )
    {
        return Err(expr
            .at
            .error("a field requires a typed input or field alias"));
    }
    let modules = path[1..]
        .iter()
        .map(|part| field_segment(part))
        .collect::<Vec<_>>()
        .join("::");
    Ok(Value {
        reads: root.reads,
        code: format!(
            "{}.bind(crate::generated::settings_access::{modules}::FIELD)",
            root.code
        ),
        kind: Kind::Field,
        projection: None,
    })
}

fn creates_text(expr: &Expr) -> bool {
    match &expr.term {
        Term::Call(path, _) => matches!(
            path[0].as_str(),
            "joinNonempty" | "id" | "fieldId" | "debug" | "fixed"
        ),
        Term::Binary("+", _, _) => true,
        Term::If(_, yes, no) => creates_text(yes) || creates_text(no),
        Term::Match(_, cases) => cases.iter().any(|(_, result)| creates_text(result)),
        _ => false,
    }
}

pub fn text(expr: &Expr, value: Value) -> String {
    if value.kind == Kind::Text && creates_text(expr) {
        value.code
    } else {
        format!("({}).to_string()", value.code)
    }
}

// A projected string can be an owned native member, a borrowed slice or a
// catalog Cow. Borrow it when every arm can borrow, otherwise return String.
fn branch(expr: &Expr, value: Value, kind: Kind, owned: bool) -> String {
    if kind == Kind::Text && owned {
        text(expr, value)
    } else if kind == Kind::Text
        && (value.kind == Kind::Native || matches!(expr.term, Term::Path(_)))
    {
        format!("AsRef::<str>::as_ref(&({}))", value.code)
    } else {
        value.code
    }
}

fn render_case(case: &[String], optional: bool) -> String {
    if case == ["none"] {
        "None".into()
    } else if optional {
        format!("Some({})", case.join("::"))
    } else {
        case.join("::")
    }
}

pub fn boolean(expr: &Expr, names: &Names) -> Result<String> {
    let result = expression(expr, names)?;
    result.check(Kind::Bool, expr)?;
    Ok(result.code)
}

pub fn expression(expr: &Expr, names: &Names) -> Result<Value> {
    lower(expr, names, |child| expression(child, names))
}

/// The controller can bind the view-only parts of a mixed expression
/// without duplicating the expression grammar or inspecting generated Rust.
pub fn lower(
    expr: &Expr,
    names: &Names,
    mut child: impl FnMut(&Expr) -> Result<Value>,
) -> Result<Value> {
    let mut reads = Reads::default();
    let mut nested = |expr: &Expr| -> Result<Value> {
        let value = child(expr)?;
        reads.view |= value.reads.view;
        reads.event |= value.reads.event;
        reads.row = reads.row.max(value.reads.row);
        Ok(value)
    };
    let mut projection = None;
    let (kind, code) = match &expr.term {
        Term::Text(text) => (Kind::Text, format!("{text:?}")),
        Term::Bool(value) => {
            projection = Some(Projection::Constant(*value));
            (Kind::Bool, value.to_string())
        }
        Term::Number(value) => (Kind::Number, value.clone()),
        Term::None => (Kind::Native, "None".into()),
        Term::Path(path) => {
            if !path[1..].iter().all(|part| identifier(part)) {
                return Err(expr
                    .at
                    .error("non-identifier segments require a projected field"));
            }
            if let Some(value) = names.get(&path[0]) {
                if path.len() == 1 {
                    return Ok(value.clone());
                }
                reads = value.reads;
                if value.kind == Kind::Field && path.len() == 2 {
                    return match path[1].as_str() {
                        "value" => Ok(Value {
                            reads,
                            ..Value::native(format!("{}.value()", value.code))
                        }),
                        "present" => Ok(Value {
                            reads,
                            code: format!("{}.present()", value.code),
                            kind: Kind::Bool,
                            projection: None,
                        }),
                        _ => Err(expr.at.error("a field exposes value and present")),
                    };
                }
                if value.kind != Kind::Native {
                    return Err(expr.at.error("expected a typed object"));
                }
                let mut result = value.code.clone();
                for part in &path[1..] {
                    result.push('.');
                    result.push_str(&snake(part));
                }
                if path.len() == 2
                    && path[1] == "workflow"
                    && let Some(Projection::Owner(scope)) = &value.projection
                {
                    projection = Some(Projection::Workflow(scope.clone()));
                }
                (Kind::Native, result)
            } else if path.len() == 2 && path.iter().all(|p| p.starts_with(char::is_uppercase)) {
                (Kind::Native, path.join("::"))
            } else {
                return Err(expr.at.error(format!("unknown binding '{}'", path[0])));
            }
        }
        Term::Unary(op, arg) => {
            let value = nested(arg)?;
            let kind = if *op == "!" { Kind::Bool } else { Kind::Number };
            value.check(kind, arg)?;
            projection = match value.projection {
                Some(Projection::Predicate(origin, feature, equal)) => {
                    Some(Projection::Predicate(origin, feature, !equal))
                }
                Some(Projection::Constant(value)) => Some(Projection::Constant(!value)),
                _ => None,
            };
            (kind, format!("{op}({})", value.code))
        }
        Term::Binary(op, lhs, rhs) => {
            let left = nested(lhs)?;
            let right = nested(rhs)?;
            let (a, b) = (&left.code, &right.code);
            match *op {
                "??" => {
                    left.check(Kind::Native, lhs)?;
                    (right.kind, format!("({a}).unwrap_or_else(|| {b})"))
                }
                "&&" | "||" => {
                    left.check(Kind::Bool, lhs)?;
                    right.check(Kind::Bool, rhs)?;
                    // A union of equalities (or intersection of exclusions)
                    // on the same owner is one exhaustive Rust pattern.
                    // Conditions on different capabilities imply no such fact.
                    if let (
                        Some(Projection::Predicate(owner, first, positive)),
                        Some(Projection::Predicate(other, second, same)),
                    ) = (&left.projection, &right.projection)
                        && owner == other
                        && positive == same
                        && *positive == (*op == "||")
                    {
                        projection = Some(Projection::Predicate(
                            owner.clone(),
                            format!("{first} | {second}"),
                            *positive,
                        ));
                    }
                    (Kind::Bool, format!("({a}) {op} ({b})"))
                }
                "==" | "!=" if matches!(rhs.term, Term::None) && left.kind == Kind::Native => {
                    // Presence does not require equality on the optional payload
                    // (in particular on a caller's opaque action message).
                    let query = if *op == "==" { "is_none" } else { "is_some" };
                    (Kind::Bool, format!("({a}).{query}()"))
                }
                "==" | "!=" | "<" | "<=" | ">" | ">=" => {
                    unify(&left, &right, expr)?;
                    if matches!(*op, "==" | "!=") {
                        for (value, feature) in [(&left, rhs), (&right, lhs)] {
                            if let Some(Projection::Workflow(scope)) = &value.projection
                                && let Term::Path(path) = &feature.term
                                && path.len() == 2
                                && path[0] == "FeatureId"
                            {
                                projection = Some(Projection::Predicate(
                                    scope.origin.clone(),
                                    path.join("::"),
                                    *op == "==",
                                ));
                            }
                        }
                    }
                    (Kind::Bool, format!("({a}) {op} ({b})"))
                }
                "+" if left.kind == Kind::Text || right.kind == Kind::Text => {
                    (Kind::Text, format!("format!(\"{{}}{{}}\", {a}, {b})"))
                }
                _ => {
                    left.check(Kind::Number, lhs)?;
                    right.check(Kind::Number, rhs)?;
                    (Kind::Number, format!("({a}) {op} ({b})"))
                }
            }
        }
        Term::If(condition, then_branch, else_branch) => {
            let test = nested(condition)?;
            test.check(Kind::Bool, condition)?;
            let test = test.code;
            let yes = nested(then_branch)?;
            let no = nested(else_branch)?;
            let kind = unify(&yes, &no, expr)?;
            let owned = creates_text(expr);
            let yes = branch(then_branch, yes, kind, owned);
            let no = branch(else_branch, no, kind, owned);
            (kind, format!("if {test} {{ {yes} }} else {{ {no} }}"))
        }
        Term::Match(subject, cases) => {
            let subject = nested(subject)?;
            let paths = cases
                .iter()
                .map(|(case, _)| case.clone())
                .collect::<Vec<_>>();
            let patterns = subject.patterns(&paths, &expr.at)?;
            let mut kind = Kind::Native;
            let owned = creates_text(expr);
            let mut arms = Vec::with_capacity(cases.len());
            for (pattern, (_, result)) in patterns.cases.iter().zip(cases) {
                let value = nested(result)?;
                value.check(kind, result)?;
                if kind == Kind::Native {
                    kind = value.kind;
                }
                arms.push((pattern, result, value));
            }
            let mut code = format!("match {} {{", subject.code);
            for (pattern, result, value) in arms {
                let value = branch(result, value, kind, owned);
                code.push_str(&format!("{pattern} => {value}, "));
            }
            code.push_str(patterns.fallback);
            code.push('}');
            if !patterns.check.is_empty() {
                code = format!("{{ {} {code} }}", patterns.check);
            }
            (kind, code)
        }
        Term::Call(path, args) => {
            if let Some(constructor) = Constructor::parse(expr) {
                let value = nested(constructor.argument)?;
                return Ok(Value {
                    reads,
                    ..Value::native(constructor.construct(&value.code))
                });
            }
            if path == &["checked"] {
                let [
                    Expr {
                        term: Term::Path(target),
                        ..
                    },
                    value,
                ] = args.as_slice()
                else {
                    return Err(expr.at.error("expected checked(IntegerType, value)"));
                };
                if !matches!(target.as_slice(), [ty] if scalar(ty) == Kind::Number && !ty.starts_with('F'))
                {
                    return Err(expr.at.error("checked requires an integer target"));
                }
                let number = nested(value)?;
                number.check(Kind::Number, value)?;
                let code = match &value.term {
                    Term::Number(literal) if literal.contains('.') => {
                        return Err(value.at.error("checked requires an integer input"));
                    }
                    Term::Number(literal) => format!("{literal}u64"),
                    _ => number.code,
                };
                let target = target[0].to_ascii_lowercase();
                return Ok(Value {
                    reads,
                    ..Value::native(format!("{target}::try_from({code}).ok()"))
                });
            }
            if (path == &["fieldId"] || path == &["fieldConstraint"])
                && let [arg] = args.as_slice()
            {
                let binding = field(arg, names)?;
                if path == &["fieldConstraint"] {
                    return Ok(Value {
                        reads: binding.reads,
                        ..Value::native(format!("({}).constraint", binding.code))
                    });
                }
                return Ok(Value {
                    reads: binding.reads,
                    kind: Kind::Text,
                    projection: None,
                    code: format!("({}).id.to_string()", binding.code),
                });
            }
            let values = args.iter().map(nested).collect::<Result<Vec<_>>>()?;
            let codes = values.iter().map(|v| v.code.as_str()).collect::<Vec<_>>();
            let args = codes.as_slice();
            let function = path.join(".");
            match (function.as_str(), args) {
                ("id", [first, rest @ ..]) => {
                    let head = if values[0].kind == Kind::Text {
                        (*first).to_owned()
                    } else {
                        format!("id_segment(&({first}))")
                    };
                    let code = if rest.is_empty() {
                        format!("({head}).to_string()")
                    } else {
                        format!(
                            "format!(\"{{}}{}\", {code}, {})",
                            ".{}".repeat(rest.len()),
                            rest.join(", "),
                            code = head
                        )
                    };
                    (Kind::Text, code)
                }
                ("enumName", [value]) => (Kind::Text, format!("enum_name({value})")),
                ("debug", [value]) => (Kind::Text, format!("format!(\"{{:?}}\", {value})")),
                ("fixed", [value, digits]) => {
                    let digits =
                        digits
                            .parse::<u8>()
                            .ok()
                            .filter(|&n| n <= 16)
                            .ok_or_else(|| {
                                expr.at
                                    .error("fixed requires a precision literal from 0 to 16")
                            })?;
                    values[0].check(Kind::Number, expr)?;
                    (Kind::Text, format!("format!(\"{{:.{digits}}}\", {value})"))
                }
                ("basename", [value]) => (
                    Kind::Text,
                    format!(
                        "std::path::Path::new({value}).file_name().and_then(|s| s.to_str()).unwrap_or({value})"
                    ),
                ),
                ("joinNonempty", [sep, rest @ ..]) if !rest.is_empty() => (
                    Kind::Text,
                    format!(
                        "join_nonempty(AsRef::<str>::as_ref(&({sep})), &[{}])",
                        rest.iter()
                            .map(|part| format!("AsRef::<str>::as_ref(&({part}))"))
                            .collect::<Vec<_>>()
                            .join(", ")
                    ),
                ),
                ("len", [value]) => (Kind::Number, format!("({value}).len()")),
                ("empty", [value]) => (Kind::Bool, format!("({value}).is_empty()")),
                _ => {
                    return Err(expr.at.error(format!(
                        "unsupported expression function or arity '{function}'"
                    )));
                }
            }
        }
    };
    if code.len() > 65536 {
        return Err(expr.at.error("expression expansion limit exceeded"));
    }
    Ok(Value {
        reads,
        code,
        kind,
        projection,
    })
}
