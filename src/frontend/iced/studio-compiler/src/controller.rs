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

/// Qualified generated type used for settings edits in owner method signatures.
const FIELD_EDIT: &str = "crate::generated::settings_access::FieldEdit";

/// Carry lexical names and branch conditions through one mounted controller scope.
#[derive(Clone, Default)]
pub struct Context {
    /// Names visible while resolving bindings at this location.
    pub current: Names,
    /// Event hooks provided by the surrounding component.
    pub handlers: BTreeMap<String, Handler>,
    /// Map local input names to the owners used for effect routing.
    pub owners: BTreeMap<String, String>,
    /// Distinguish separate component instances that declare identically named actions.
    pub instance: usize,
    /// Conditions that must still hold for this branch to receive an action.
    pub guards: Vec<String>,
    /// Presence tests protecting access to values under optional parents.
    pub present: Vec<String>,
    /// Permission and visibility conditions checked at the action site.
    pub enabled: Vec<String>,
    /// Iteration scope for captured row facts, with zero reserved for the mount.
    pub row: usize,
    /// Optional page identity used to qualify actions and authorize operations.
    pub page: Option<String>,
}

impl Context {
    /// Copy branch restrictions, page and iteration scope while retaining this component's own
    /// names.
    pub fn inherit(&mut self, parent: &Self) {
        self.guards.clone_from(&parent.guards);
        self.enabled.clone_from(&parent.enabled);
        self.present.clone_from(&parent.present);
        self.page.clone_from(&parent.page);
        self.row = parent.row;
    }

    /// Derive a case name from the page prefix and Pascal-cased action name.
    pub fn variant(&self, name: &str) -> String {
        format!("{}{}", self.page.as_deref().unwrap_or(""), pascal(name))
    }
}

/// Represent a resolved event hook together with its typed call requirements.
#[derive(Clone)]
pub struct Handler {
    /// Generated statements executed when the event reaches the handler.
    pub body: String,
    /// Declared payload names and types used to validate the forwarding site.
    pub params: Params,
    /// Whether executing this hook requires access to the external owner.
    owner: bool,
}

/// One generated state member with its initialization and reset policy.
struct Field {
    /// Declaration span for mapping generated state diagnostics.
    at: Span,
    /// Expansion sites leading to the declaring component.
    chain: Vec<Span>,
    /// Unique member spelling in the generated state record.
    name: String,
    /// Rust storage type for this state value.
    ty: String,
    /// Initializer reused for initial mounting and applicable resets.
    init: String,
    /// Keep the field’s current value on branch or view unmount while its owning state survives.
    retained: bool,
    /// Expression describing when this field remains mounted, empty when no conditional reset is
    /// needed.
    mounted: String,
}

/// Defer authorization of an input operation with its exact source and workflow context.
struct Access {
    /// Call site to report if the operation is outside its permitted scope.
    at: Span,
    /// Import and mount path covering the operation.
    chain: Vec<Span>,
    /// Workflows in which the typed input grants this operation.
    scope: Workflows,
    /// Name of the member requested on the input owner.
    operation: String,
    /// Page context used when checking workflow authorization.
    page: Option<String>,
}

/// Choose the route that consumes a generated action.
#[derive(Clone, Copy, PartialEq)]
enum Delivery {
    /// Apply an operation through the component's local controller state.
    Local,
    /// Deliver an operation through the surrounding application owner.
    Owner,
    /// Forward a typed settings change with its edit cadence.
    Field,
}

/// Collect a typed action, its reducer statements and the branches allowed to deliver it.
struct Message {
    /// Origin of the generated action case.
    at: Span,
    /// Mount ancestry attached to diagnostics for this case.
    chain: Vec<Span>,
    /// Ordered Rust payload types carried by the action.
    args: Vec<String>,
    /// Generated operations evaluated when the action is admitted.
    body: String,
    /// Distinct conjunctions representing the branches that can issue this action.
    paths: BTreeSet<String>,
    /// Whether evaluation depends on a mutable external owner.
    owner: bool,
    /// Dispatch policy selected when the message is registered.
    delivery: Delivery,
    /// Originating workflow page carried into generated routing.
    page: Option<String>,
}

impl Message {
    /// Initialize a local action with a copied source chain and no observed delivery sites.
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

    /// Record the current branch conjunction and associate the message with its page.
    fn record(&mut self, ctx: &Context) {
        self.paths.insert(ctx.guards.join(" && "));
        self.page.clone_from(&ctx.page);
    }

    /// Require guards when there is at least one recorded use and every use is conditional.
    fn guarded(&self) -> bool {
        !self.paths.is_empty() && !self.paths.contains("")
    }

    /// Search emitted statements and required branch tests for a substring.
    fn uses(&self, name: &str) -> bool {
        self.body.contains(name) || (self.guarded() && self.paths.iter().any(|p| p.contains(name)))
    }
}

/// Each use of an operation retains its own active branch. Two checkboxes
/// can issue the same owner message while only one is still reachable.
#[derive(PartialEq, Eq, PartialOrd, Ord)]
struct Route {
    /// Use the active row's captured facts when checking this route.
    row: bool,
    /// Destination action case, absent for a forwarded event.
    target: Option<String>,
    /// Combined branch and permission predicate distinguishing otherwise identical uses.
    guard: String,
}

/// Assemble typed state, actions and route-specific checks for one generated controller.
#[derive(Default)]
pub struct Controller {
    /// Select generated local event mapping and capture the view facts needed by handlers.
    pub automatic: bool,
    /// Reuse a site variant only when target, row policy and predicate agree.
    routes: BTreeMap<Route, String>,
    /// Index captured expressions by row, guard and generated value to avoid repeated view reads.
    captures: BTreeMap<(usize, String, String), usize>,
    /// Accumulate delivery tests that must execute while a repeated element's facts remain in
    /// scope.
    row_checks: Vec<(String, String)>,
    /// State fields in declaration order for initialization and reset.
    fields: Vec<Field>,
    /// Registered message definitions indexed by generated case name.
    messages: BTreeMap<String, Message>,
    /// Reuse a component instance's action body across multiple sites.
    variants: BTreeMap<(usize, String), String>,
    /// Required owner methods paired with their checked argument type lists.
    methods: BTreeMap<String, Vec<String>>,
    /// Pending authorization checks for effects and their source contexts.
    accesses: Vec<Access>,
    /// Record whether the owner must provide focus restoration.
    focus: bool,
    /// Track whether generated actions require mutable state.
    mutating: bool,
    /// Track whether generated handling requires the external owner interface.
    uses_owner: bool,
}

/// Translate a Studio type into the Rust representation used by generated state.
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

/// Format a nonempty comma-separated argument tuple and omit parentheses for a unit case.
fn arguments(items: &[String]) -> String {
    if items.is_empty() {
        String::new()
    } else {
        format!("({})", items.join(", "))
    }
}

/// Borrow the path and arguments of a call or bare action path. Reject other expression forms.
fn invocation(expr: &Expr) -> Result<(&[String], &[Expr])> {
    match &expr.term {
        Term::Call(path, args) => Ok((path, args)),
        Term::Path(path) => Ok((path, &[])),
        _ => Err(expr.at.error("expected an action or capability")),
    }
}

/// Materialize text and native identities for owned action payloads while preserving scalar
/// expressions.
fn owned(value: &Value, ty: &str) -> String {
    match scalar(ty) {
        Kind::Native => format!("({}).identity()", value.code),
        Kind::Text => format!("({}).to_string()", value.code),
        _ => value.code.clone(),
    }
}

/// Require a declared input and valid operation name, then derive the owner method spelling.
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
    /// Choose automatic delivery and start with empty state, routing and capture collections.
    pub fn new(automatic: bool) -> Self {
        Self {
            automatic,
            ..Self::default()
        }
    }

    /// Resolve a lexical alias before names leave scope. Preserve pure projections for further
    /// borrowing and separate view reads in mixed expressions.
    pub fn binding(&mut self, expr: &Expr, ctx: &Context) -> Result<Value> {
        self.resolve(expr, &ctx.current, ctx, false)
    }

    /// Lower mixed event and view expressions and capture view-only subexpressions when requested.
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

    /// Reuse one guarded view projection for the same expression and row, then mark the result as
    /// an event-time read.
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

    /// Clone a branch context and narrow its names under the selected condition when resolvable.
    pub fn guarded(&mut self, ctx: &Context, condition: &Expr, positive: bool) -> Result<Context> {
        let mut context = ctx.clone();
        if let Some(test) = self.branch_value(condition, ctx)? {
            let op = if positive { "" } else { "!" };
            context.guards.push(format!("{op}({})", test.code));
            narrow(&mut context.current, condition, positive);
        }
        Ok(context)
    }

    /// Recheck event-dependent permissions during delivery while keeping view-only permissions
    /// fixed for the render lease. Leave local state lifetime unchanged.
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

    /// Combine conditional visibility rules in order and add the resulting expression to delivery
    /// checks.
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

    /// Capture whether an optional value exists so an event can test its presence.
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

    /// Require resolvable branches for automatic mapping and permit explicit owners to handle
    /// unresolved conditions.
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

    /// Choose a message route by target and active guards. Record row-local checks where their
    /// captured facts are still available.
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

    /// Save the current count of row checks before entering an element.
    pub fn checkpoint(&self) -> usize {
        self.row_checks.len()
    }

    /// Consume checks added after the checkpoint and apply them inside the element's iteration
    /// scope. Each row is checked before its mount maps the message.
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

    /// Select the guarded route for forwarding an existing owner action.
    pub fn forward(&mut self, ctx: &Context) -> String {
        self.route(None, ctx)
    }

    /// Register a typed owner call, prefixing the workflow identity on routed pages.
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

    /// Build an owner edit call from a cadence and vector of typed settings changes.
    fn edit(&mut self, ctx: &Context, at: &Span, cadence: &str, edits: &str) -> Result<String> {
        self.operation(
            ctx,
            at,
            "edit",
            &["EditCadence".into(), format!("Vec<{FIELD_EDIT}>")],
            &[cadence.into(), format!("vec![{edits}]")],
        )
    }

    /// Register a field-input message that propagates edit construction errors and preserves
    /// cadence.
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

    /// Return a routed empty action for an event that the owner explicitly ignores.
    pub fn ignored(&mut self, at: &Span, chain: &[Span], ctx: &Context) -> Result<String> {
        let variant = ctx.variant("Ignored");
        let mut message = Message::new(at, chain, Vec::new(), String::new());
        message.delivery = Delivery::Owner;
        self.register(&variant, message, ctx)?;
        Ok(self.route(Some(&variant), ctx))
    }

    /// Record a message's branch context and validate its generated variant against prior uses.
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

    /// Declare component state with source locations, type, initialization and conditional
    /// lifetime.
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

    /// Require all uses of an owner method to agree on its argument types.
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

    /// Resolve each use of a local action under its own guards while sharing the instance's
    /// reducer.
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

    /// Bind typed action parameters to event arguments and compile the statements into a message.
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

    /// Resolve the supplied component event handler in its caller's context and check its
    /// parameters.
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

    /// Build a routed operation directly from the input capability and its typed payload.
    fn direct(
        &mut self,
        ctx: &Context,
        at: &Span,
        chain: &[Span],
        names: &Names,
        (path, args): (&[String], &[Expr]),
        event_type: Option<String>,
    ) -> Result<(String, Vec<String>)> {
        let method = self.effect(ctx, names, path, at, chain)?;
        let (mut types, payload) = Self::payload(args, names)?;
        types.extend(event_type);
        let variant = ctx.variant(&method);
        let variables = (0..types.len())
            .map(|i| format!("arg{i}"))
            .collect::<Vec<_>>();
        let body = self.operation(ctx, at, &method, &types, &variables)?;
        let mut message = Message::new(at, chain, types, body);
        message.delivery = Delivery::Owner;
        self.register(&variant, message, ctx)?;
        Ok((self.route(Some(&variant), ctx), payload))
    }

    /// Resolve action arguments into parallel type and owned expression lists.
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

    /// Require the final change argument to carry the widget event, optionally through a
    /// constructor.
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
        let payload_type = message_type(event_type);
        let event = constructor
            .as_ref()
            .map_or_else(|| payload_type.clone(), |variant| variant.ty.to_owned());
        let (variant, payload) =
            self.direct(ctx, &expr.at, chain, names, (path, args), Some(event))?;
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

    /// Resolve a typed owner operation and retain its workflow access check when needed.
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

    /// Compile action expressions, preserving conditional branches and narrowing names separately
    /// for each arm.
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
        let (variant, payload) = self.direct(ctx, &expr.at, chain, names, (path, args), None)?;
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

    /// Determine whether a statement sequence can reach a component event with no supplied handler.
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

    /// Lower action statements into reducer code while tracking state mutations and owner
    /// requirements.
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

    /// Emit delivery with frame validity and per-site guards while row checks remain attached to
    /// their elements. Recheck the emitting branch even when it closes within a single input batch.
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

    /// Generate guarded fact initializers belonging to the requested row scope.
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

    /// Capture mount-level facts and reset inactive conditional state before borrowing it for
    /// rendering.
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

    /// Emit controller state, typed actions, owner requirements and dispatch with source mappings
    /// for access checks.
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
