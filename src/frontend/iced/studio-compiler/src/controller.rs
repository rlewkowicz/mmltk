//! Lower site events into a closed message enum and direct typed reducer.
//! Effect calls occur only in update. Fallible admission precedes publishing
//! the next local state and any requested focus operation.
use crate::diagnostic::{Result, SourceMap, Span};
use crate::expression::{
    Constructor, Kind, Names, Projection, Reads, Value, Workflows, boolean, expression, field,
    lower, narrow, scalar, snake,
};
use crate::parser::{
    Action, Authority, Binding, Expr, Params, Statement, Template, Term, identifier,
};
use crate::resolve::Host;
use crate::style::pascal;
use std::collections::{BTreeMap, BTreeSet};

const FIELD_EDIT: &str = "crate::generated::settings_access::FieldEdit";

#[derive(Clone, Default)]
pub struct Context {
    pub current: Names,
    pub handlers: BTreeMap<String, Handler>,
    pub owners: BTreeMap<String, String>,
    pub instance: usize,
    pub guards: Vec<String>,
    pub present: Vec<String>,
    pub enabled: Vec<String>,
    pub row: usize,
    pub page: Option<String>,
}

impl Context {
    pub fn inherit(&mut self, parent: &Self) {
        self.guards.clone_from(&parent.guards);
        self.enabled.clone_from(&parent.enabled);
        self.present.clone_from(&parent.present);
        self.page.clone_from(&parent.page);
        self.row = parent.row;
    }

    pub fn variant(&self, name: &str) -> String {
        format!("{}{}", self.page.as_deref().unwrap_or(""), pascal(name))
    }
}

#[derive(Clone)]
pub struct Handler {
    pub body: String,
    pub params: Params,
    owner: bool,
}

struct Field {
    at: Span,
    chain: Vec<Span>,
    name: String,
    ty: String,
    init: String,
    retained: bool,
    mounted: String,
}

struct Access {
    at: Span,
    chain: Vec<Span>,
    scope: Workflows,
    operation: String,
    page: Option<String>,
}

#[derive(Clone, Copy, PartialEq)]
enum Delivery {
    Local,
    Owner,
    Field,
}

struct Message {
    at: Span,
    chain: Vec<Span>,
    args: Vec<String>,
    body: String,
    paths: BTreeSet<String>,
    owner: bool,
    delivery: Delivery,
    page: Option<String>,
}

impl Message {
    fn new(at: &Span, chain: &[Span], args: Vec<String>, body: String) -> Self {
        Self {
            at: at.clone(),
            chain: chain.to_vec(),
            args,
            body,
            paths: BTreeSet::new(),
            delivery: Delivery::Local,
            owner: false,
            page: None,
        }
    }

    fn record(&mut self, ctx: &Context) {
        self.paths.insert(ctx.guards.join(" && "));
        self.page.clone_from(&ctx.page);
    }

    fn guarded(&self) -> bool {
        !self.paths.is_empty() && !self.paths.contains("")
    }

    fn uses(&self, name: &str) -> bool {
        self.body.contains(name) || (self.guarded() && self.paths.iter().any(|p| p.contains(name)))
    }
}

/// Each use of an operation retains its own active branch. Two checkboxes
/// can issue the same owner message while only one is still reachable.
#[derive(PartialEq, Eq, PartialOrd, Ord)]
struct Route {
    row: bool,
    target: Option<String>,
    guard: String,
}

#[derive(Default)]
pub struct Controller {
    pub automatic: bool,
    routes: BTreeMap<Route, String>,
    captures: BTreeMap<(usize, String, String), usize>,
    row_checks: Vec<(String, String)>,
    fields: Vec<Field>,
    messages: BTreeMap<String, Message>,
    variants: BTreeMap<(usize, String), String>,
    methods: BTreeMap<String, Vec<String>>,
    accesses: Vec<Access>,
    focus: bool,
    mutating: bool,
    uses_owner: bool,
}

pub fn rust_type(ty: &str) -> String {
    match ty {
        "Bool" => "bool".into(),
        "Text" | "Id" => "String".into(),
        _ if scalar(ty) == Kind::Number => ty.to_ascii_lowercase(),
        _ => format!("<{ty} as Identity>::Key"),
    }
}

/// Embedded controls and direct owner operations exchange concrete messages.
/// Catalog parameters of local actions use their owner identity instead.
pub fn message_type(ty: &str) -> String {
    if scalar(ty) == Kind::Native {
        ty.to_owned()
    } else {
        rust_type(ty)
    }
}

fn arguments(items: &[String]) -> String {
    if items.is_empty() {
        String::new()
    } else {
        format!("({})", items.join(", "))
    }
}

fn invocation(expr: &Expr) -> Result<(&[String], &[Expr])> {
    match &expr.term {
        Term::Call(path, args) => Ok((path, args)),
        Term::Path(path) => Ok((path, &[])),
        _ => Err(expr.at.error("expected an action or capability")),
    }
}

fn owned(value: &Value, ty: &str) -> String {
    match scalar(ty) {
        Kind::Native => format!("({}).identity()", value.code),
        Kind::Text => format!("({}).to_string()", value.code),
        _ => value.code.clone(),
    }
}

fn effect_name(ctx: &Context, path: &[String], at: &Span) -> Result<String> {
    let [input, operation] = path else {
        return Err(at.error("expected an owner operation"));
    };
    if !identifier(operation) {
        return Err(at.error("invalid operation identifier"));
    }
    let owner = ctx
        .owners
        .get(input)
        .ok_or_else(|| at.error("action needs a declared input"))?;
    Ok(format!("{}_{}", snake(owner), snake(operation)))
}

impl Controller {
    pub fn new(automatic: bool) -> Self {
        Self {
            automatic,
            ..Self::default()
        }
    }

    // Resolve aliases while their lexical names are available. A pure
    // projection can be borrowed through further member access. A mixed
    // expression must separate its view reads before it becomes an alias.
    pub fn binding(&mut self, expr: &Expr, ctx: &Context) -> Result<Value> {
        self.resolve(expr, &ctx.current, ctx, false)
    }

    fn resolve(&mut self, expr: &Expr, names: &Names, ctx: &Context, bind: bool) -> Result<Value> {
        let value = expression(expr, names)?;
        if !self.automatic || !value.reads.view {
            return Ok(value);
        }
        if value.reads.event {
            return lower(expr, names, |part| self.resolve(part, names, ctx, true));
        }
        Ok(if bind {
            self.capture(value, ctx)
        } else {
            value
        })
    }

    fn capture(&mut self, mut value: Value, ctx: &Context) -> Value {
        if !self.automatic || !value.reads.view {
            return value;
        }
        // Only the selected projection crosses into the mapper. A presence
        // check protects aliases introduced by nested optional branches.
        let init = if value.kind == Kind::Text {
            format!("({}).to_string()", value.code)
        } else {
            format!("Clone::clone(&({}))", value.code)
        };
        let guard = ctx.present.join(" && ");
        let optional = !guard.is_empty();
        let next = self.captures.len();
        let row = if optional { ctx.row } else { value.reads.row };
        let index = self.captures.entry((row, guard, init)).or_insert(next);
        value.code = if optional {
            format!("(*_fact_{index}.as_ref().expect(\"present site binding\"))")
        } else {
            format!("_fact_{index}")
        };
        value.reads = Reads::EVENT;
        value
    }

    pub fn guarded(&mut self, ctx: &Context, condition: &Expr, positive: bool) -> Result<Context> {
        let mut context = ctx.clone();
        if let Some(test) = self.branch_value(condition, ctx)? {
            let op = if positive { "" } else { "!" };
            context.guards.push(format!("{op}({})", test.code));
            narrow(&mut context.current, condition, positive);
        }
        Ok(context)
    }

    // Visibility and disabled state affect delivery, never local lifetime.
    pub fn permission(&mut self, ctx: &mut Context, expr: &Expr, positive: bool) -> Result<()> {
        // A view-only permission is fixed for the valid render lease.
        // Only local state can change within one input batch.
        let test = self.binding(expr, ctx)?;
        if !test.reads.event {
            return Ok(());
        }
        let op = if positive { "" } else { "!" };
        ctx.enabled.push(format!("{op}({})", test.code));
        Ok(())
    }

    pub fn visibility(
        &mut self,
        ctx: &mut Context,
        rules: &[crate::style::Visibility<'_>],
    ) -> Result<()> {
        let mut visible = "true".to_owned();
        for rule in rules {
            let tests = rule
                .tests
                .iter()
                .map(|expr| {
                    self.resolve(expr, &ctx.current, ctx, true)
                        .map(|value| format!("({})", value.code))
                })
                .collect::<Result<Vec<_>>>()?;
            let condition = tests.join(" && ");
            visible = if tests.is_empty() {
                (!rule.hidden).to_string()
            } else if rule.hidden {
                format!("!({condition}) && ({visible})")
            } else {
                format!("({condition}) || ({visible})")
            };
        }
        ctx.enabled.push(format!("({visible})"));
        Ok(())
    }

    pub fn presence(&mut self, value: &Value, ctx: &Context) -> String {
        self.capture(
            Value {
                kind: Kind::Bool,
                reads: value.reads,
                ..Value::native(format!("({}).is_some()", value.code))
            },
            ctx,
        )
        .code
    }

    pub fn branch_value(&mut self, expr: &Expr, ctx: &Context) -> Result<Option<Value>> {
        let result = self.resolve(expr, &ctx.current, ctx, true);
        // Explicit owners can resolve a row by identity in their own reducer.
        // The automatic mapper has no such fallback.
        if self.automatic {
            result.map(Some)
        } else {
            Ok(result.ok())
        }
    }

    fn route(&mut self, target: Option<&str>, ctx: &Context) -> String {
        let name = target.unwrap_or("Forward");
        if !self.automatic {
            return name.to_owned();
        }
        let site = self.routes.len();
        let guard = ctx
            .guards
            .iter()
            .chain(&ctx.enabled)
            .map(String::as_str)
            .collect::<Vec<_>>()
            .join(" && ");
        let row = ctx.row != 0 && !guard.is_empty();
        let variant = self
            .routes
            .entry(Route {
                target: target.map(str::to_owned),
                row,
                guard: guard.clone(),
            })
            .or_insert_with(|| format!("{name}AtSite{site}"))
            .clone();
        if row {
            let args = if target.is_some_and(|name| self.messages[name].args.is_empty()) {
                ""
            } else {
                "(..)"
            };
            self.row_checks
                .push((format!("Action::{variant}{args}"), guard));
        }
        variant
    }

    pub fn checkpoint(&self) -> usize {
        self.row_checks.len()
    }

    // A row's facts exist only inside its iteration. Check messages there,
    // before the mount's mapper, without retaining a row or indexing a
    // second collection by position. Nested elements consume their own checks.
    pub fn checked_element(&mut self, checkpoint: usize, element: String) -> String {
        if self.row_checks.len() == checkpoint {
            return element;
        }
        let checks = self.row_checks.drain(checkpoint..).collect::<BTreeSet<_>>();
        let mut arms = String::new();
        for (pattern, test) in checks {
            arms.push_str(&format!("{pattern} if !({test}) => None, "));
        }
        let current = if arms.contains("next.") {
            "let next = &*source.borrow(); "
        } else {
            ""
        };
        let setup = if current.is_empty() {
            ""
        } else {
            "let source = instance.clone(); "
        };
        format!(
            "{{ {setup}let child: Element<'_, Action> = {element}; child.map_local(move |event| {{ {current}match event {{ {arms}_ => Some(event) }} }}) }}"
        )
    }

    pub fn forward(&mut self, ctx: &Context) -> String {
        self.route(None, ctx)
    }

    fn operation(
        &mut self,
        ctx: &Context,
        at: &Span,
        name: &str,
        params: &[String],
        payload: &[String],
    ) -> Result<String> {
        let mut types = Vec::new();
        let mut args = Vec::new();
        if let Some(page) = &ctx.page {
            types.push("FeatureId".into());
            args.push(format!("FeatureId::{page}"));
        }
        types.extend_from_slice(params);
        args.extend_from_slice(payload);
        self.method(name, &types, at)?;
        Ok(format!("owner.{name}({})?;", args.join(", ")))
    }

    fn edit(&mut self, ctx: &Context, at: &Span, cadence: &str, edits: &str) -> Result<String> {
        self.operation(
            ctx,
            at,
            "edit",
            &["EditCadence".into(), format!("Vec<{FIELD_EDIT}>")],
            &[cadence.into(), format!("vec![{edits}]")],
        )
    }

    pub fn field_input(&mut self, at: &Span, chain: &[Span], ctx: &Context) -> Result<String> {
        let args = vec![
            "EditCadence".into(),
            format!("Result<{FIELD_EDIT}, String>"),
        ];
        let body = self.edit(ctx, at, "arg0", "arg1?")?;
        let variant = ctx.variant("Edit");
        let mut message = Message::new(at, chain, args, body);
        message.delivery = Delivery::Field;
        self.register(&variant, message, ctx)?;
        Ok(self.route(Some(&variant), ctx))
    }

    pub fn ignored(&mut self, at: &Span, chain: &[Span], ctx: &Context) -> Result<String> {
        let variant = ctx.variant("Ignored");
        let mut message = Message::new(at, chain, Vec::new(), String::new());
        message.delivery = Delivery::Owner;
        self.register(&variant, message, ctx)?;
        Ok(self.route(Some(&variant), ctx))
    }

    fn register(&mut self, variant: &str, mut message: Message, ctx: &Context) -> Result<()> {
        if let Some(previous) = self.messages.get_mut(variant) {
            if previous.body != message.body
                || previous.args != message.args
                || previous.page != ctx.page
                || previous.delivery != message.delivery
            {
                return Err(message.at.error("conflicting capability and action names"));
            }
            previous.record(ctx);
        } else {
            message.record(ctx);
            self.messages.insert(variant.into(), message);
        }
        Ok(())
    }

    pub fn field(
        &mut self,
        declaration: &crate::parser::Declaration,
        chain: &[Span],
        ctx: &mut Context,
    ) -> Result<Value> {
        let Binding::State {
            retained,
            ty,
            value: init,
        } = &declaration.binding
        else {
            unreachable!("only state declarations are lowered as fields")
        };
        let retained = *retained;
        let name = &declaration.name;
        let value = expression(init, &Names::new())?;
        value.check(scalar(ty), init)?;
        if scalar(ty) == Kind::Native {
            return Err(init
                .at
                .error(format!("unsupported local state type '{ty}'")));
        }
        let mut field = snake(name);
        if let Some(page) = &ctx.page {
            field = format!("{}_{field}", snake(page));
        }
        if self.fields.iter().any(|f| f.name == field) {
            field = format!("{field}_{}", ctx.instance);
        }
        if self.fields.iter().any(|f| f.name == field) {
            return Err(init.at.error("colliding local state field"));
        }
        self.fields.push(Field {
            at: declaration.at.clone(),
            chain: chain.to_vec(),
            name: field.clone(),
            retained,
            ty: rust_type(ty),
            init: owned(&value, ty),
            mounted: if retained {
                String::new()
            } else {
                ctx.guards.join(" && ")
            },
        });
        ctx.current.insert(
            name.to_owned(),
            Value {
                reads: Reads::EVENT,
                code: format!("next.{field}"),
                kind: scalar(ty),
                projection: None,
            },
        );
        Ok(Value {
            reads: Reads::default(),
            code: format!("_state.{field}"),
            kind: scalar(ty),
            projection: None,
        })
    }

    fn method(&mut self, name: &str, types: &[String], at: &Span) -> Result<()> {
        if let Some(previous) = self.methods.get(name) {
            if previous != types {
                return Err(at.error(format!("inconsistent argument types for '{name}'")));
            }
        } else {
            self.methods.insert(name.into(), types.to_vec());
        }
        Ok(())
    }

    fn local(
        &mut self,
        action: &Action,
        template: &Template,
        ctx: &Context,
        chain: &[Span],
    ) -> Result<String> {
        let mut variant = ctx.variant(&action.name);
        let signature = (ctx.instance, variant.clone());
        // Revalidate access under each distinct use site's branch. Only the
        // generated message and reducer are shared across those sites.
        let message = self.prepare(action, template, ctx, chain)?;
        if let Some(variant) = self.variants.get(&signature) {
            self.messages.get_mut(variant).unwrap().record(ctx);
            let name = variant.clone();
            return Ok(self.route(Some(&name), ctx));
        }
        if self.messages.contains_key(&variant) {
            variant.push_str(&format!("At{}", ctx.instance));
        }
        if self.messages.contains_key(&variant) {
            return Err(action.at.error("colliding action names"));
        }
        self.register(&variant, message, ctx)?;
        self.variants.insert(signature, variant.clone());
        Ok(self.route(Some(&variant), ctx))
    }

    fn prepare(
        &mut self,
        action: &Action,
        template: &Template,
        ctx: &Context,
        chain: &[Span],
    ) -> Result<Message> {
        let mut values = ctx.current.clone();
        let mut types = BTreeMap::new();
        let mut args = Vec::new();
        for (index, (name, ty)) in action.params.iter().enumerate() {
            let arg = format!("arg{index}");
            values.insert(
                name.clone(),
                Value {
                    reads: Reads::EVENT,
                    code: arg,
                    kind: scalar(ty),
                    projection: None,
                },
            );
            let ty = rust_type(ty);
            types.insert(name.clone(), ty.clone());
            args.push(ty);
        }
        self.uses_owner = false;
        let body = self.body(template, ctx, &action.body, &values, &types, chain)?;
        let mut message = Message::new(&action.at, chain, args, body);
        message.owner = self.uses_owner;
        Ok(message)
    }

    pub fn handler(
        &mut self,
        expr: &Expr,
        declared: &Params,
        template: &Template,
        ctx: &Context,
        chain: &[Span],
    ) -> Result<Handler> {
        let (path, args) = invocation(expr)?;
        let [name] = path else {
            return Err(expr
                .at
                .error("an emitted event must bind to a local action"));
        };
        let action = template
            .action(name)
            .ok_or_else(|| expr.at.error("unknown event handler"))?;
        if !declared
            .iter()
            .map(|(_, ty)| ty)
            .eq(action.params.iter().map(|(_, ty)| ty))
            || args.len() != declared.len()
            || args
                .iter()
                .any(|arg| !matches!(&arg.term, Term::Path(path) if path == &["$event"]))
        {
            return Err(expr.at.error("event handler payload mismatch"));
        }
        // An emitted event invokes its lexical handler synchronously. It
        // does not introduce a second externally deliverable message.
        let handler = self.prepare(action, template, ctx, chain)?;
        Ok(Handler {
            body: handler.body,
            owner: handler.owner,
            params: declared.clone(),
        })
    }

    fn direct(
        &mut self,
        ctx: &Context,
        at: &Span,
        chain: &[Span],
        method: &str,
        types: Vec<String>,
    ) -> Result<String> {
        let variant = ctx.variant(method);
        let variables = (0..types.len())
            .map(|i| format!("arg{i}"))
            .collect::<Vec<_>>();
        let body = self.operation(ctx, at, method, &types, &variables)?;
        let mut message = Message::new(at, chain, types, body);
        message.delivery = Delivery::Owner;
        self.register(&variant, message, ctx)?;
        Ok(self.route(Some(&variant), ctx))
    }

    fn payload(args: &[Expr], names: &Names) -> Result<(Vec<String>, Vec<String>)> {
        let mut payload = Vec::new();
        let mut types = Vec::new();
        for arg in args {
            if let Some(constructor) = Constructor::parse(arg) {
                types.push(constructor.ty.to_owned());
                let value = expression(constructor.argument, names)?;
                payload.push(constructor.construct(&value.code));
                continue;
            }
            let (ty, source) = match &arg.term {
                Term::Path(parts) if matches!(parts.as_slice(), [_, member] if member == "feature") => {
                    ("FeatureId", arg)
                }
                Term::Path(parts)
                    if parts.len() == 2
                        && parts
                            .iter()
                            .all(|p| identifier(p) && p.starts_with(char::is_uppercase)) =>
                {
                    (parts[0].as_str(), arg)
                }
                Term::Call(operation, values) if operation == &["typed"] => {
                    let [
                        Expr {
                            term: Term::Path(name),
                            ..
                        },
                        value,
                    ] = values.as_slice()
                    else {
                        return Err(arg.at.error("expected typed(Type, value)"));
                    };
                    if !matches!(name.as_slice(), [ty] if identifier(ty) && ty.starts_with(char::is_uppercase))
                    {
                        return Err(arg.at.error("expected a named payload type"));
                    }
                    (name[0].as_str(), value)
                }
                _ => {
                    return Err(arg
                        .at
                        .error("bind a typed action parameter for this operation"));
                }
            };
            let value = expression(source, names)?;
            value.check(scalar(ty), source)?;
            types.push(message_type(ty));
            if scalar(ty) == Kind::Native {
                payload.push(if matches!(arg.term, Term::Call(_, _)) {
                    format!("<{ty} as Clone>::clone(&({}))", value.code)
                } else {
                    value.code
                });
            } else {
                payload.push(owned(&value, ty));
            }
        }
        Ok((types, payload))
    }

    pub fn change(
        &mut self,
        expr: &Expr,
        event_type: &str,
        names: &Names,
        template: &Template,
        ctx: &Context,
        chain: &[Span],
    ) -> Result<String> {
        let (path, args) = invocation(expr)?;
        let Some((event, args)) = args.split_last() else {
            return Err(expr.at.error("change requires one $event argument"));
        };
        let constructor = Constructor::parse(event);
        let value = constructor
            .as_ref()
            .map_or(event, |variant| variant.argument);
        if !matches!(&value.term, Term::Path(path) if path == &["$event"]) {
            return Err(expr.at.error("change requires one $event argument"));
        }
        if let [name] = path {
            let action = template
                .action(name)
                .ok_or_else(|| expr.at.error("unknown change handler"))?;
            if scalar(event_type) == Kind::Native
                || constructor.is_some()
                || !args.is_empty()
                || !matches!(action.params.as_slice(), [(_, ty)] if ty == event_type)
            {
                return Err(expr
                    .at
                    .error(format!("input requires a {event_type} handler")));
            }
            let variant = self.local(action, template, ctx, chain)?;
            return Ok(format!("Action::{variant}"));
        }
        let method = self.effect(ctx, names, path, &expr.at, chain)?;
        let (mut types, payload) = Self::payload(args, names)?;
        let payload_type = message_type(event_type);
        types.push(
            constructor
                .as_ref()
                .map_or_else(|| payload_type.clone(), |variant| variant.ty.to_owned()),
        );
        let variant = self.direct(ctx, &expr.at, chain, &method, types)?;
        if payload.is_empty() && constructor.is_none() {
            return Ok(format!("Action::{variant}"));
        }
        // Evaluate each identity once before constructing the callback. Its
        // closure must never capture a borrowed model row or input owner.
        let mut code = String::new();
        if !payload.is_empty() {
            code.push_str("{ ");
        }
        let mut invocation = Vec::new();
        for (index, value) in payload.iter().enumerate() {
            code.push_str(&format!("let captured_{index} = {value}; "));
            invocation.push(format!("Clone::clone(&captured_{index})"));
        }
        let event = constructor.map_or_else(
            || "event".to_owned(),
            |variant| variant.construct(&format!("{{ let value: {payload_type} = event; value }}")),
        );
        invocation.push(event);
        code.push_str(&format!(
            "move |event| Action::{variant}{}",
            arguments(&invocation)
        ));
        if !payload.is_empty() {
            code.push_str(" }");
        }
        Ok(code)
    }

    fn effect(
        &mut self,
        ctx: &Context,
        names: &Names,
        path: &[String],
        at: &Span,
        chain: &[Span],
    ) -> Result<String> {
        let method = effect_name(ctx, path, at)?;
        let scope = match names.get(&path[0]).and_then(|v| v.projection.as_ref()) {
            Some(Projection::Scoped) => return Ok(method),
            Some(Projection::Owner(scope)) => scope,
            _ => return Err(at.error("operation requires a typed input")),
        };
        self.accesses.push(Access {
            at: at.clone(),
            chain: chain.to_vec(),
            scope: scope.clone(),
            operation: path[1].clone(),
            page: ctx.page.clone(),
        });
        Ok(method)
    }

    pub fn event(
        &mut self,
        expr: &Expr,
        names: &Names,
        template: &Template,
        ctx: &Context,
        chain: &[Span],
    ) -> Result<String> {
        match &expr.term {
            Term::If(condition, yes, no) => {
                let mut branch = |action: &Expr, positive| {
                    let mut names = names.clone();
                    narrow(&mut names, condition, positive);
                    let guarded = self.guarded(ctx, condition, positive)?;
                    self.event(action, &names, template, &guarded, chain)
                };
                let yes = branch(yes, true)?;
                let no = branch(no, false)?;
                let condition = boolean(condition, names)?;
                return Ok(format!("if {condition} {{ {yes} }} else {{ {no} }}"));
            }
            Term::None => return Ok("None".into()),
            _ => {}
        }
        let (path, args) = invocation(expr)?;
        if let [name] = path {
            let action = template
                .action(name)
                .ok_or_else(|| expr.at.error(format!("unknown action '{name}'")))?;
            if args.len() != action.params.len() {
                return Err(expr.at.error("wrong action arity"));
            }
            if self.unhandled(template, ctx, &action.body) {
                return Ok("None".into());
            }
            let mut payload = Vec::new();
            for (arg, (_, ty)) in args.iter().zip(&action.params) {
                let value = expression(arg, names)?;
                value.check(scalar(ty), arg)?;
                payload.push(owned(&value, ty));
            }
            let variant = self.local(action, template, ctx, chain)?;
            return Ok(format!("Some(Action::{variant}{})", arguments(&payload)));
        }
        let method = self.effect(ctx, names, path, &expr.at, chain)?;
        let (types, payload) = Self::payload(args, names)?;
        let variant = self.direct(ctx, &expr.at, chain, &method, types)?;
        let action = format!("Action::{variant}{}", arguments(&payload));
        if args.is_empty() {
            let input = names
                .get(&path[0])
                .ok_or_else(|| expr.at.error("missing owner input"))?;
            Ok(format!(
                "{}.{}.then_some({action})",
                input.code,
                snake(&path[1])
            ))
        } else {
            Ok(format!("Some({action})"))
        }
    }

    fn unhandled(&self, template: &Template, ctx: &Context, body: &[Statement]) -> bool {
        body.iter().any(|statement| match statement {
            Statement::Emit(expr) => {
                invocation(expr).is_ok_and(|(path, _)| !ctx.handlers.contains_key(&path[0]))
            }
            Statement::If(_, yes, no) => {
                self.unhandled(template, ctx, yes) || self.unhandled(template, ctx, no)
            }
            Statement::Invoke(expr) => invocation(expr).is_ok_and(|(path, _)| {
                template
                    .action(&path[0])
                    .is_some_and(|a| self.unhandled(template, ctx, &a.body))
            }),
            _ => false,
        })
    }

    fn body(
        &mut self,
        template: &Template,
        ctx: &Context,
        statements: &[Statement],
        names: &Names,
        types: &BTreeMap<String, String>,
        chain: &[Span],
    ) -> Result<String> {
        let mut code = String::new();
        for statement in statements {
            match statement {
                Statement::Assign(name, expr) => {
                    let target = &names[name];
                    let value = self.resolve(expr, names, ctx, true)?;
                    value.check(target.kind, expr)?;
                    let value = if target.kind == Kind::Text {
                        format!("({}).to_string()", value.code)
                    } else {
                        value.code
                    };
                    code.push_str(&format!("{} = {value};\n", target.code));
                    self.mutating = true;
                }
                Statement::If(test, yes, no) => {
                    let value = self.resolve(test, names, ctx, true)?;
                    value.check(Kind::Bool, test)?;
                    code.push_str(&format!("if {} {{\n", value.code));
                    let mut branch = |statements: &[Statement], positive| {
                        let mut locals = names.clone();
                        narrow(&mut locals, test, positive);
                        self.body(template, ctx, statements, &locals, types, chain)
                    };
                    code.push_str(&branch(yes, true)?);
                    if !no.is_empty() {
                        code.push_str("} else {\n");
                        code.push_str(&branch(no, false)?);
                    }
                    code.push_str("}\n");
                }
                Statement::Invoke(expr) => {
                    let (path, args) = invocation(expr)?;
                    if path[0] == "restoreFocus" {
                        let target = expression(&args[0], names)?.code;
                        let scope = expression(&args[1], names)?.code;
                        code.push_str(&format!(
                            "focus = Some((({target}).to_string(), ({scope}).to_string()));\n"
                        ));
                        self.focus = true;
                        self.uses_owner = true;
                    } else {
                        let action = template.action(&path[0]).unwrap();
                        let mut locals = names.clone();
                        let mut local_types = types.clone();
                        for ((name, ty), arg) in action.params.iter().zip(args) {
                            let value = self.resolve(arg, names, ctx, true)?;
                            value.check(scalar(ty), arg)?;
                            locals.insert(name.clone(), value);
                            local_types.insert(name.clone(), rust_type(ty));
                        }
                        code.push_str(&self.body(
                            template,
                            ctx,
                            &action.body,
                            &locals,
                            &local_types,
                            chain,
                        )?);
                    }
                }
                Statement::Dispatch(expr) => {
                    self.uses_owner = true;
                    let (path, args) = invocation(expr)?;
                    let method = self.effect(ctx, names, path, &expr.at, chain)?;
                    let mut params = Vec::new();
                    let mut payload = Vec::new();
                    for arg in args {
                        let Term::Path(path) = &arg.term else {
                            return Err(arg.at.error("dispatch requires a typed parameter"));
                        };
                        let ty = types
                            .get(&path[0])
                            .ok_or_else(|| arg.at.error("unknown typed action parameter"))?;
                        params.push(ty.clone());
                        payload.push(expression(arg, names)?.code);
                    }
                    code.push_str(&self.operation(ctx, &expr.at, &method, &params, &payload)?);
                    code.push('\n');
                }
                Statement::Emit(expr) => {
                    let (path, args) = invocation(expr)?;
                    let handler = ctx
                        .handlers
                        .get(&path[0])
                        .ok_or_else(|| expr.at.error("missing emitted event handler"))?;
                    let mut payload = Vec::new();
                    for (arg, (_, expected)) in args.iter().zip(&handler.params) {
                        let value = self.resolve(arg, names, ctx, true)?;
                        value.check(scalar(expected), arg)?;
                        payload.push(value.code);
                    }
                    code.push_str("{\n");
                    if !payload.is_empty() {
                        let vars: Vec<_> = (0..payload.len()).map(|i| format!("arg{i}")).collect();
                        code.push_str(&format!(
                            "let ({},) = ({},);\n",
                            vars.join(", "),
                            payload.join(", ")
                        ));
                    }
                    self.uses_owner |= handler.owner;
                    code.push_str(&handler.body);
                    code.push_str("}\n");
                }
                Statement::Edit(at, changes) => {
                    self.uses_owner = true;
                    let mut args = Vec::new();
                    let mut seen = BTreeSet::new();
                    for (path, value) in changes {
                        let field = field(
                            &Expr {
                                at: at.clone(),
                                term: Term::Path(path.clone()),
                            },
                            names,
                        )?;
                        if !seen.insert(field.code.clone()) {
                            return Err(at.error("duplicate alias in grouped edit"));
                        }
                        let value = expression(value, names)?;
                        args.push(format!("({}).edit({})?", field.code, value.code));
                    }
                    code.push_str(&self.edit(
                        ctx,
                        at,
                        "EditCadence::Immediate",
                        &args.join(", "),
                    )?);
                    code.push('\n');
                }
            }
        }
        Ok(code)
    }

    // Input batches can contain another event after a disclosure was
    // closed. Check the emitting branch against this instance immediately
    // before reducing or forwarding, including native slot content.
    pub fn local_delivery(&self, map: &mut SourceMap, single: bool) -> Result<()> {
        map.line("drop(rendered); let deliver = move |event| { if !frame.valid() { return None; } match event {");
        for (route, variant) in &self.routes {
            let message = route.target.as_ref().map(|key| &self.messages[key]);
            let args = if let Some(message) = message {
                map.mark(&message.at, &message.chain, "delivery");
                let variables = (0..message.args.len())
                    .map(|i| format!("arg{i}"))
                    .collect::<Vec<_>>();
                arguments(&variables)
            } else {
                "(action)".into()
            };
            map.line(format!("Action::{variant}{args} => {{"));
            if (!route.row && route.guard.contains("next."))
                || message.is_some_and(|m| m.body.contains("next."))
            {
                map.line("let next = &mut *instance.borrow_mut();");
            }
            if !route.row && !route.guard.is_empty() {
                map.line(format!("if !({}) {{ return None; }}", route.guard));
            }
            match message {
                None => {
                    map.line("Some(action) }");
                }
                Some(m) if m.delivery != Delivery::Local => {
                    map.line(format!(
                        "Some(self::Action::{}{args}) }}",
                        route.target.as_ref().unwrap()
                    ));
                }
                Some(m) if m.owner => {
                    return Err(m
                        .at
                        .error("actions with effects or focus need an owner controller"));
                }
                Some(m) => {
                    map.line(m.body.clone());
                    map.line("None }");
                }
            }
        }
        map.line("} };");
        map.line(if single {
            "child.map_local(deliver)"
        } else {
            "elements.into_iter().map(|child| child.map_local(deliver.clone())).collect()"
        });
        Ok(())
    }

    pub fn projections(&self, row: usize) -> String {
        let mut initial = String::new();
        for ((scope, guard, value), index) in &self.captures {
            if *scope != row {
                continue;
            }
            let init = if guard.is_empty() {
                value.clone()
            } else {
                format!("({guard}).then(|| {value})")
            };
            initial.push_str(&format!("let _fact_{index} = {init}; "));
        }
        initial
    }

    pub fn prepare_mount(&self) -> String {
        let mut initial = self.projections(0);
        // Reconcile dependencies on owner input changes as well as local
        // mutations. The next render is the first point at which both exist.
        for field in self.fields.iter().filter(|field| !field.mounted.is_empty()) {
            initial.push_str(&format!(
                "{{ let next = &mut *instance.borrow_mut(); if !({}) {{ next.{} = {}; }} }}",
                field.mounted, field.name, field.init
            ));
        }
        initial.push_str("let rendered = instance.borrow(); let _state = &*rendered;");
        initial
    }

    pub fn write(
        &self,
        map: &mut SourceMap,
        inputs: &[String],
        root: &Template,
        host: Host,
        generic: bool,
    ) {
        let automatic = self.automatic;
        let routed = !root.routes.is_empty();
        let mut emitted = BTreeSet::new();
        for access in &self.accesses {
            let check = access
                .scope
                .authorize(&access.operation, access.page.as_deref());
            if !check.is_empty() && emitted.insert(check.clone()) {
                map.mark(&access.at, &access.chain, "operation scope");
                map.line(format!("const _: () = {{ {check} }};"));
            }
        }
        if !generic && (self.fields.is_empty() || automatic) {
            map.line("#[derive(Default)] pub(crate) struct State {}");
        }
        if let Some(first) = self.fields.first() {
            let state = if automatic { "LocalState" } else { "State" };
            map.mark(&first.at, &first.chain, "state");
            map.line(format!(
                "#[derive(Clone, Debug)] pub(crate) struct {state} {{"
            ));
            for field in &self.fields {
                map.mark(&field.at, &field.chain, "field");
                map.line(format!("pub(crate) {}: {},", field.name, field.ty));
            }
            map.line("}");
            map.mark(&first.at, &first.chain, "initializer");
            map.line(format!(
                "impl Default for {state} {{ fn default() -> Self {{ Self {{"
            ));
            for field in &self.fields {
                map.mark(&field.at, &field.chain, "initial value");
                map.line(format!("{}: {},", field.name, field.init));
            }
            map.line("} } }");
            let mut ordinary = self
                .fields
                .iter()
                .filter(|field| !field.retained)
                .peekable();
            if host != Host::Entry || ordinary.peek().is_some() {
                let origin = ordinary.peek().copied().unwrap_or(first);
                map.mark(&origin.at, &origin.chain, "unmount");
                map.line(format!(
                    "impl {state} {{ pub(crate) fn unmount(&mut self) {{"
                ));
                for field in ordinary {
                    map.mark(&field.at, &field.chain, "reset");
                    map.line(format!("self.{} = {};", field.name, field.init));
                }
                map.line("} }");
            }
        }
        for name in ["Action", "Event"] {
            let internal = name == "Event";
            if generic && !internal {
                continue;
            }
            if internal && !automatic {
                break;
            }
            if let Some(origin) = self
                .messages
                .values()
                .find(|m| m.delivery == Delivery::Local)
                .or_else(|| self.messages.values().next())
            {
                map.mark(&origin.at, &origin.chain, "actions");
            }
            let visibility = if internal { "" } else { "pub(crate) " };
            let params = if generic && self.routes.keys().any(|r| r.target.is_none()) {
                "<M>"
            } else {
                ""
            };
            map.line(format!(
                "#[derive(Clone, Debug)] {visibility}enum {name}{params} {{"
            ));
            if internal {
                for (route, variant) in &self.routes {
                    let args = if let Some(target) = &route.target {
                        let message = &self.messages[target];
                        map.mark(&message.at, &message.chain, "action");
                        arguments(&message.args)
                    } else if generic {
                        "(M)".into()
                    } else {
                        "(Action)".into()
                    };
                    map.line(format!("{variant}{args},"));
                }
            } else {
                for (variant, message) in &self.messages {
                    if automatic && message.delivery == Delivery::Local {
                        continue;
                    }
                    map.mark(&message.at, &message.chain, "action");
                    map.line(format!("{variant}{},", arguments(&message.args)));
                }
            }
            map.line("}");
        }
        if automatic || self.messages.is_empty() {
            return;
        }
        if routed {
            map.line(
                "impl Action { pub(crate) fn origin(&self) -> Option<FeatureId> { match self {",
            );
            for (variant, message) in &self.messages {
                let args = if message.args.is_empty() { "" } else { "(..)" };
                let page = message
                    .page
                    .as_ref()
                    .map_or_else(|| "None".into(), |page| format!("Some(FeatureId::{page})"));
                map.line(format!("Action::{variant}{args} => {page},"));
            }
            map.line("} } }");
        }
        // Stateless direct actions are already delivered to the typed
        // owner, which validates the active workflow and current draft.
        // Operation scopes were proven above. Only a local reducer needs
        // another dispatch interface and its own branch checks.
        let stateless = self.fields.is_empty();
        let page = root.declarations.iter().any(|d| {
            matches!(
                d.binding,
                Binding::Input {
                    authority: Authority::Page,
                    ..
                }
            )
        });
        if !routed
            && self.messages.values().all(|m| match m.delivery {
                Delivery::Owner => stateless || !m.guarded(),
                Delivery::Field => stateless && page,
                Delivery::Local => false,
            })
        {
            return;
        }
        let owner = !self.methods.is_empty() || self.focus;
        if owner {
            map.line("pub(crate) trait Controller {");
            for (name, types) in &self.methods {
                let args = types
                    .iter()
                    .enumerate()
                    .map(|(i, ty)| format!(", arg{i}: {ty}"))
                    .collect::<String>();
                map.line(format!("fn {name}(&mut self{args}) -> Result<(), String>;"));
            }
            if self.focus {
                map.line("fn restore_focus(&mut self, target: String, scope: String);");
            }
            map.line("}");
        }
        let mut args = vec!["&mut self".to_owned(), "action: Action".to_owned()];
        if owner {
            args.push("owner: &mut impl Controller".into());
        }
        for input in inputs {
            if let Some((name, _)) = input.split_once(':')
                && (self.messages.values().any(|m| m.uses(name))
                    || self.mutating && self.fields.iter().any(|f| f.mounted.contains(name)))
            {
                args.push(input.clone());
            }
        }
        map.line(format!(
            "impl State {{ pub(crate) fn update({}) -> Result<(), String> {{",
            args.join(", ")
        ));
        if self.mutating {
            map.line("let mut next = self.clone();");
        } else if self.messages.values().any(|m| m.uses("next.")) {
            map.line("let next = &*self;");
        }
        if self.focus {
            map.line("let mut focus = None;");
        }
        map.line("match action {");
        for (variant, message) in &self.messages {
            let variables = (0..message.args.len())
                .map(|i| format!("arg{i}"))
                .collect::<Vec<_>>();
            map.mark(&message.at, &message.chain, "reducer");
            map.line(format!("Action::{variant}{} => {{", arguments(&variables)));
            if message.guarded() {
                let condition = message
                    .paths
                    .iter()
                    .cloned()
                    .collect::<Vec<_>>()
                    .join(" || ");
                map.line(format!("if !({condition}) {{ return Ok(()); }}"));
            }
            map.line(message.body.clone());
            map.line("}");
        }
        map.line("}");
        if self.mutating {
            // Ordinary descendants leave with their branch. Commit the
            // reset only after all fallible work has succeeded.
            for field in self.fields.iter().filter(|f| !f.mounted.is_empty()) {
                map.line(format!(
                    "if !({}) {{ next.{} = {}; }}",
                    field.mounted, field.name, field.init
                ));
            }
            map.line("*self = next;");
        }
        if self.focus {
            map.line(
                "if let Some((target, scope)) = focus { owner.restore_focus(target, scope); }",
            );
        }
        map.line("Ok(()) } }");
    }
}
