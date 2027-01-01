use crate::controller::{Context, Controller, message_type, rust_type};
use crate::diagnostic::{Result, SourceMap, Span};
use crate::expression::{
    Kind, Names, Reads, Value, boolean, expression, field, narrow, scalar, snake, text,
};
use crate::parser::{Authority, Binding, Expr, Node, Term, identifier};
use crate::reader::InputKind;
use crate::resolve::{self, Component, Content, Edit, Input, Project};
use crate::style::{self, Classes};
use std::collections::{BTreeMap, BTreeSet};
use std::rc::Rc;

/// Keep literal captions borrowable and own formatted text that could otherwise reference a local
/// binding.
fn fragment(expr: &Expr, value: Value) -> String {
    let content = if matches!(expr.term, Term::Text(_)) {
        value.code
    } else {
        text(expr, value)
    };
    format!("({content}).into()")
}

/// Retain the lexical and controller context for expanding a component invocation.
#[derive(Clone)]
struct Scope<'p> {
    /// Borrow the component declaration whose body is being expanded.
    component: &'p Component,
    /// Resolve template names against the current binding scope.
    names: Names,
    /// Supplied node groups indexed by the receiving slot name.
    slots: BTreeMap<String, Fill<'p>>,
    /// Part substitutions available during this component expansion.
    parts: BTreeMap<String, String>,
    /// Action names, permissions and branch state visible at this site.
    controller: Context,
    /// Record whether this scope participates in keyed iteration.
    keyed: bool,
}

/// Preserve the caller's lexical scope while expanding content in a receiving component.
#[derive(Clone)]
struct Fill<'p> {
    /// Borrow slot content in the order supplied by the caller.
    nodes: Vec<&'p Node>,
    /// Retain access to the caller's bindings for nested expansion.
    caller: Rc<Scope<'p>>,
    /// Optional origin for reporting where a slot was filled.
    at: Option<&'p Span>,
}

impl<'p> Scope<'p> {
    /// Begin a component with empty bindings, slots and controller context.
    fn new(component: &'p Component) -> Self {
        Self {
            component,
            names: Names::new(),
            slots: BTreeMap::new(),
            parts: BTreeMap::new(),
            controller: Context::default(),
            keyed: false,
        }
    }

    /// Introduce a nonshadowing row alias. Grant typed owner access only for rows projected from a
    /// declared owner.
    fn row(&mut self, source: &Expr, alias: &str, local: String) -> Result<()> {
        if !identifier(alias) || self.names.contains_key(alias) {
            return Err(source.at.error("invalid or shadowed row alias"));
        }
        self.names.insert(alias.into(), Value::native(local));
        // Only a row borrowed through a declared owner may project another
        // typed input. A display prop never acquires that authority.
        if let Term::Path(path) = &source.term
            && self.controller.owners.contains_key(&path[0])
        {
            self.controller.owners.insert(alias.into(), alias.into());
        }
        Ok(())
    }
}

/// Collect generation state while expanding a mount into mapped Rust code.
struct Mount<'p, 'm> {
    /// Resolved project supplying components, styles and preview capabilities.
    project: &'p Project,
    /// Borrow the route declarations used to build the page outlet.
    routes: &'m [resolve::Route<'p>],
    /// Use compiled layout indices to attach templates and inherited styles.
    layouts: &'m crate::bindings::Layouts<'p>,
    /// Append generated statements and their source locations to the enclosing map.
    map: &'m mut SourceMap,
    /// Track expansion sites from the enclosing call to the current component.
    chain: Vec<Span>,
    /// Count expanded work against the generation limit.
    expanded: usize,
    /// Assign identities to actual rendered children across flattened slots and branches.
    rendered: u32,
    /// Allocate distinct local identities as expansion introduces new sites.
    next: usize,
    /// Accumulate state, typed handlers and per-use guards for this mount.
    controller: Controller,
    /// Keys for direct layout children, reset when entering a rendered child.
    keys: Option<Vec<String>>,
    /// A repeated region contributes children to the enclosing layout.
    repeated: bool,
    /// Track native slots inside keyed subtrees that can retain an earlier layout on duplicate
    /// input.
    native_slots: Vec<(&'p str, bool)>,
    /// Known effective child count after expansion, absent when branch sizes vary.
    arity: Option<usize>,
    /// Generated expressions awaiting the enclosing list's final arity.
    pending: Vec<usize>,
    /// Current style layout context used when checking child placement.
    layout: style::Layout,
    /// Literal control identities tracked for this mount.
    ids: resolve::LiteralIds<'p>,
    /// Generated input sites indexed by association so a label can resolve exactly one target.
    inputs: BTreeMap<String, Vec<usize>>,
    /// Enclosing row identities incorporated into control associations.
    row_keys: Vec<String>,
    /// Page and input type combinations already checked for feature compatibility.
    pages: BTreeSet<(String, Option<String>)>,
    /// Source sites awaiting resolution of their associated input.
    labels: Vec<(Span, String)>,
    /// Indicate that a native child needs a flow item wrapper and parent styling.
    nested: bool,
    /// Track whether an enclosing button can take an accessible name from a single nondecorative
    /// glyph.
    button_alt: Option<Option<String>>,
    /// Allow layout-only mounts to preserve the caller's native message type.
    pure: bool,
}

/// Return the style and control facts required while constructing one element.
struct Attributes<'a> {
    /// Conditional display rules used to guard input delivery.
    visibility: Vec<style::Visibility<'a>>,
    /// Record whether the generated element needs motion handling.
    motion: bool,
    /// Record whether styles supply button-specific paint.
    button_paint: bool,
    /// Resolved layout facts to pass to child generation.
    layout: style::Layout,
    /// Optional typed field binding supplied to an input.
    bound: Option<String>,
}

/// Compile the resolved project to Rust, a source map and optional preview capability bytes. Return
/// a diagnostic if expansion fails.
pub fn generate(project: &Project) -> Result<(String, String, Option<Vec<u8>>)> {
    let mut map = SourceMap::new(project.origins());
    let layouts = crate::bindings::Layouts::collect(project)?;
    layouts.emit(project, &mut map);
    let mut modules = BTreeSet::new();
    let mut locals = Vec::new();
    map.line("// Generated by mmltk-studio-compiler.");
    for (symbol, (at, value)) in project.shared.dimensions()? {
        map.mark(at, &[], "exported dimension");
        map.line(format!("pub(crate) const {symbol}: f32 = {value:?};"));
    }
    let mut fonts = Vec::new();
    for (index, asset) in project.assets.iter().enumerate() {
        map.mark(&Span::start(&asset.name), &[], "asset");
        if let Some(image) = &asset.image {
            let (width, height, offset) = (image.width, image.height, image.offset);
            let length = 4 * width * height;
            if offset == 0 {
                map.line("static IMAGE_PIXELS: &[u8] = include_bytes!(\"studio.rgba\");");
            }
            map.line(format!(
                "static ASSET_{index}: element::ImageAsset = element::ImageAsset {{ \
                 slot: {index}, size: iced::Size::new({width}, {height}), \
                 pixels: IMAGE_PIXELS.split_at({offset}).1.split_at({length}).0 }};"
            ));
        } else {
            let name = asset.name.strip_prefix("@assets/").unwrap();
            fonts.push(format!("ASSET_{index}"));
            map.line(format!("pub(crate) static ASSET_{index}: &[u8] = include_bytes!(concat!(env!(\"CARGO_MANIFEST_DIR\"), {:?}));", format!("/assets/{name}")));
        }
    }
    map.line(format!(
        "pub(crate) static FONT_ASSETS: [&[u8]; {}] = [{}];",
        fonts.len(),
        fonts.join(", ")
    ));
    for (file, host) in &project.mounts {
        let name = file
            .rsplit('/')
            .next()
            .unwrap()
            .strip_suffix(".studio.html")
            .unwrap();
        let module = snake(name);
        if !identifier(name) || !modules.insert(module.clone()) {
            return Err(format!("invalid or duplicate mount name '{name}'"));
        }
        let routes =
            resolve::routes(&project.components[file].template).collect::<Result<Vec<_>>>()?;
        let mut mount = Mount {
            routes: &routes,
            project,
            layouts: &layouts,
            map: &mut map,
            chain: Vec::new(),
            expanded: 0,
            rendered: 0,
            next: 0,
            controller: Controller::new(
                *host == resolve::Host::View && project.components[file].has_state,
            ),
            keys: None,
            repeated: false,
            native_slots: Vec::new(),
            arity: Some(0),
            pending: Vec::new(),
            layout: style::Layout::default(),
            ids: resolve::LiteralIds::default(),
            inputs: BTreeMap::new(),
            row_keys: Vec::new(),
            pages: BTreeSet::new(),
            labels: Vec::new(),
            nested: false,
            button_alt: None,
            pure: false,
        };
        if mount.emit(&module, &project.components[file], *host)? {
            locals.push(module);
        }
    }
    // A closed set of typed call sites, with no lookup or allocation when
    // every controller is explicitly owned by the application.
    if !locals.is_empty() {
        map.line("type LocalTable<T> = std::cell::RefCell<std::collections::HashMap<");
        map.line("    (Option<usize>, &'static std::panic::Location<'static>),");
        map.line("    (Option<u64>, std::rc::Rc<std::cell::RefCell<T>>),");
        map.line(">>;");
        map.line("impl local::Frame {");
        map.line("#[track_caller] fn mount<T: Default>(&self, table: &LocalTable<T>) -> std::rc::Rc<std::cell::RefCell<T>> {");
        map.line(
            "let key = (self.page.map(|page| page as usize), std::panic::Location::caller());",
        );
        map.line("let mut entries = table.borrow_mut();");
        map.line("let (epoch, state) = entries.entry(key).or_default();");
        map.line("*epoch = Some(self.epoch); state.clone()");
        map.line("} }");
    }
    map.line("#[derive(Default)] pub(crate) struct Instances {");
    for module in &locals {
        map.line(format!("{module}: LocalTable<{module}::LocalState>,"));
    }
    map.line("}");
    map.line("impl Instances { fn retire(&self, _previous: u64) {");
    for module in &locals {
        map.line(format!(
            "for (epoch, state) in self.{module}.borrow_mut().values_mut() {{"
        ));
        map.line("if epoch.is_some_and(|seen| seen != _previous) { *epoch = None; state.borrow_mut().unmount(); }");
        map.line("}");
    }
    map.line("} }");
    let cap = if let Some(draft) = &project.preview {
        Some(draft.prepare(&mut map, &project.layouts, &layouts.signature)?)
    } else {
        map.line(r#"#[cfg(target_arch="wasm32")] pub(crate) mod preview {
            pub(crate) fn install(_: &str) -> Result<(), &str> { Err("Studio site was built without authoring support") }
        }"#);
        None
    };
    let (rust, mapping) = map.finish();
    Ok((rust, mapping, cap))
}

impl<'p> Mount<'p, '_> {
    /// Choose the mount's action type, caller message parameter or an inferred forwarding type.
    fn message(&self) -> &'static str {
        if !self.pure {
            "Action"
        } else if self.controller.automatic {
            // Inferred from the routes. Only a native forwarding route
            // needs to carry the caller's message type.
            "_"
        } else {
            "M"
        }
    }

    /// Append an element expression and remember its line for later arity resolution.
    fn element(&mut self, code: String) {
        self.pending.push(self.map.line(code));
    }

    /// Wrap a native element as a flow item only when it has an enclosing layout.
    fn native(&mut self, code: String) {
        self.element(if self.nested {
            format!("flow::Item::native({code})")
        } else {
            code
        });
    }

    /// Construct a control association scoped by module, instance, enclosing row keys and local ID.
    fn association(&self, instance: usize, id: &str) -> String {
        let keys = self.row_keys.join(", ");
        format!(r#"format!("{{}}/{instance}/{{:?}}/{{}}", module_path!(), ({keys}), {id})"#)
    }

    /// Resolve pending direct children into a single element or collection without shifting mapped
    /// lines.
    fn bind_elements(&mut self, declaration: usize, ty: &str, single: bool) {
        let binding = if single {
            format!("let child: {ty};")
        } else if self.arity == Some(0) {
            format!("let elements: Vec<{ty}> = Vec::new();")
        } else {
            let init = match self.arity {
                Some(n) => format!("Vec::with_capacity({n})"),
                None => "Vec::new()".to_owned(),
            };
            format!("let mut elements: Vec<{ty}> = {init};")
        };
        self.map.revise(declaration, |_| binding);
        let first = self.pending.partition_point(|&line| line < declaration);
        for line in self.pending.drain(first..) {
            self.map.revise(line, |code| {
                if single {
                    format!("child = {code};")
                } else {
                    format!("elements.push({code});")
                }
            });
        }
    }

    /// Generate a mount's signature, input checks, route handling and rendered output.
    fn emit(
        &mut self,
        module: &str,
        component: &'p Component,
        host: resolve::Host,
    ) -> Result<bool> {
        self.map.line(format!("pub(crate) mod {module} {{"));
        self.map.line("use super::*;");
        // Pure layout mounts can accept existing native elements of the
        // caller's message type. Normal site calls still expand inline.
        let declarations = &component.template.declarations;
        self.pure = component.template.actions.is_empty()
            && declarations.iter().all(|d| {
                !matches!(
                    d.binding,
                    Binding::Input { .. } | Binding::State { .. } | Binding::Event { .. }
                )
            })
            && declarations
                .iter()
                .any(|d| matches!(d.binding, Binding::Prop(_, None) | Binding::Slot { .. }));
        let mut args = Vec::new();
        if !self.pure {
            args.push("_state: &State".to_owned());
        }
        let mut root = Scope::new(component);
        let menu = &component.template.menu;
        if !menu.is_empty() {
            // An exhaustive native match checks the command set. Labels and
            // their order remain data, even when multiple labels are equal.
            self.map
                .line("#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub(crate) enum MenuCommand {");
            for item in menu {
                self.map.mark(&item.at, &self.chain, "menu command");
                self.map.line(format!("{},", item.command));
            }
            self.map.line("}");
            self.map
                .line("pub(crate) const MENU: &[(MenuCommand, &str)] = &[");
            for item in menu {
                self.map.mark(&item.at, &self.chain, "menu item");
                self.map.line(format!(
                    "(MenuCommand::{}, {:?}),",
                    item.command, item.label
                ));
            }
            self.map.line("];");
        }
        if let Some(route) = self.routes.first() {
            self.map.mark(&route.node.at, &self.chain, "routes");
            self.map.line("pub(crate) struct Route { pub(crate) feature: FeatureId, pub(crate) label: &'static str, pub(crate) id: &'static str }");
            self.map.line(
                "pub(crate) const ROUTES: [Route; crate::generated::FEATURE_ID_VALUES.len()] = [",
            );
            for &resolve::Route {
                feature,
                node,
                label,
                id,
                ..
            } in self.routes
            {
                self.map.mark(&node.at, &self.chain, "route");
                self.map.line(format!(
                    "Route {{ feature: FeatureId::{feature}, label: {label:?}, id: {id:?} }},"
                ));
            }
            self.map.line("];");
            self.map.line(
                "pub(crate) const fn route(feature: FeatureId) -> &'static Route { match feature {",
            );
            for (index, route) in self.routes.iter().enumerate() {
                let feature = route.feature;
                self.map.mark(&route.node.at, &self.chain, "route lookup");
                self.map
                    .line(format!("FeatureId::{feature} => &ROUTES[{index}],"));
            }
            self.map.line("} }");
            root.names.insert("routes".into(), Value::native("ROUTES"));
        }
        let slots: BTreeMap<_, _> = resolve::descendants(&component.template.children)
            .into_iter()
            .filter(|node| node.tag == "slot")
            .map(|node| Ok((node.slot_name()?, node)))
            .collect::<Result<_>>()?;
        let element = format!("Element<'a, {}>", if self.pure { "M" } else { "Action" });
        let mut slot_arguments = BTreeMap::new();
        let mut native_outlet = false;
        for decl in declarations {
            if self.pure
                || matches!(
                    decl.binding,
                    Binding::Prop(_, None) | Binding::Slot { optional: false }
                )
                || slots
                    .get(decl.name.as_str())
                    .is_some_and(|slot| slot.get("message").is_some())
            {
                let name = &decl.name;
                match &decl.binding {
                    Binding::Prop(ty, None) => {
                        let kind = scalar(ty);
                        let ty = if ty == "Field" {
                            return Err(decl
                                .at
                                .error("a Field prop requires a typed parent binding"));
                        } else if ty == "Interaction" {
                            format!(
                                "impl FnOnce(iced::Length, iced::Length, {element}) -> {element}"
                            )
                        } else if ty.starts_with('[') {
                            format!("impl std::borrow::Borrow<{ty}> + 'a")
                        } else if ty == "OptionAction" {
                            if !self.pure {
                                return Err(decl
                                    .at
                                    .error("Action? parameters require a pure layout"));
                            }
                            "Option<M>".to_owned()
                        } else if ty == "ScrollPosition" {
                            "&'a ScrollPosition".to_owned()
                        } else if let Some(inner) = ty
                            .strip_prefix("Option")
                            .filter(|t| scalar(t) != Kind::Native)
                        {
                            format!("Option<{}>", rust_type(inner))
                        } else {
                            message_type(ty)
                        };
                        let parameter = format!("prop_{}", snake(name));
                        args.push(format!("{parameter}: {ty}"));
                        root.names.insert(
                            name.clone(),
                            Value {
                                reads: Reads::VIEW,
                                code: parameter,
                                kind,
                                projection: None,
                            },
                        );
                    }
                    Binding::Slot { optional } => {
                        let slot = slots.get(name.as_str());
                        let ty = if let Some(key) = slot.and_then(|node| node.get("keyed")) {
                            let key = rust_type(key.literal()?);
                            format!("impl IntoIterator<Item = ({key}, {element})>")
                        } else if slot.is_some_and(|node| node.get("many").is_some()) {
                            format!("Vec<{element}>")
                        } else if let Some(message) = slot.and_then(|node| node.get("message")) {
                            let ty = message_type(message.literal()?);
                            let element = format!("Element<'a, {ty}>");
                            if *optional {
                                format!("Option<{element}>")
                            } else {
                                element
                            }
                        } else if slot.is_none() && !*optional {
                            // All required slots used by routes share one borrowed outlet.
                            // The selected arm calls its named method with its feature.
                            native_outlet = true;
                            continue;
                        } else if *optional {
                            format!("Option<{element}>")
                        } else {
                            element.clone()
                        };
                        slot_arguments.insert(name.as_str(), args.len());
                        args.push(format!("slot_{name}: {ty}"));
                    }
                    _ => {}
                }
            }
            if let Binding::Input { ty, .. } = &decl.binding {
                let name = format!("input_{}", decl.name);
                args.push(format!("{name}: &{ty}"));
                root.controller
                    .owners
                    .insert(decl.name.clone(), decl.name.clone());
                root.controller
                    .current
                    .insert(decl.name.clone(), Value::input(name.clone()));
                root.names.insert(decl.name.clone(), Value::native(name));
            }
        }
        if native_outlet {
            args.push("outlet: crate::view::router::Outlet<'a>".into());
            if self.pure {
                self.map.line("type M = crate::message::Message;");
            }
        }
        let generics = if self.pure && !native_outlet {
            "'a, M: Clone + 'a"
        } else {
            "'a"
        };
        let signature_at = self.map.line(" {");
        if self.project.preview.is_some() {
            self.map.line("let _site=preview::values();");
        }
        let setup = self.map.line("");
        let declaration = self.map.line("");
        self.component(root)?;
        let automatic = self.controller.automatic;
        if automatic {
            let mut binding = format!(
                "use self::Event as Action; let frame = local::Frame::current().unwrap_or_default(); \
                 let instance = frame.mount(&frame.store.instances.{module}); "
            );
            binding.push_str(&self.controller.prepare_mount());
            self.map.revise(setup, |_| binding);
        }
        // Resolve the signature on its existing line, without expanding
        // the component a second time or shifting any source-map lines.
        let single = self.arity == Some(1);
        self.bind_elements(
            declaration,
            &format!("Element<'a, {}>", self.message()),
            single,
        );
        let result = if single {
            element
        } else {
            format!("Vec<{element}>")
        };
        for (slot, retained) in &self.native_slots {
            if *retained {
                let argument = &mut args[slot_arguments[slot]];
                *argument = argument.replace("'a", "'static");
            }
        }
        let caller = if automatic { "#[track_caller] " } else { "" };
        let signature = format!(
            "{caller}pub(crate) fn view<{generics}>({}) -> {result}",
            args.join(", ")
        );
        self.map
            .revise(signature_at, |body| format!("{signature}{body}"));
        let mut associated = BTreeSet::new();
        for (at, target) in &self.labels {
            let Some([line]) = self.inputs.get(target).map(Vec::as_slice) else {
                return Err(at.error("label must refer to exactly one input in its template"));
            };
            if associated.insert(*line) {
                self.map.revise(*line, |line| format!(
                    "let disabled = a.disabled; let association = {target}; {line} let control = label::target(control, association, disabled);",
                ));
            }
        }
        if automatic {
            self.controller.local_delivery(self.map, single)?;
        } else {
            self.map.line(if single { "child" } else { "elements" });
        }
        self.map.line("}");
        if !self.pure || automatic {
            self.controller.write(
                self.map,
                &args[usize::from(!self.pure)..],
                &component.template,
                host,
                self.pure,
            );
        }
        self.map.line("}");
        Ok(automatic)
    }

    /// Expand declarations and template content in the component's own lexical scope.
    fn component(&mut self, mut scope: Scope<'p>) -> Result<()> {
        let component = scope.component;
        scope.controller.instance = self.expanded;
        let fields = resolve::field_aliases(self.project, component);
        for (alias, id) in &component.assets {
            scope
                .names
                .insert(alias.clone(), Value::native(format!("ASSET_{id}")));
        }
        for decl in &component.template.declarations {
            let name = &decl.name;
            let code = match &decl.binding {
                Binding::Input { ty, authority } => {
                    let authority = if ty == "Workspace" && !component.template.routes.is_empty() {
                        Authority::Global
                    } else {
                        *authority
                    };
                    let input = scope
                        .names
                        .get_mut(name)
                        .ok_or_else(|| decl.at.error(format!("missing input '{name}'")))?;
                    if authority == Authority::Global {
                        self.map.mark(&decl.at, &self.chain, "global input");
                        self.map.line(format!("require_global({});", input.code));
                    } else if authority == Authority::Page
                        && self
                            .pages
                            .insert((ty.clone(), scope.controller.page.clone()))
                    {
                        self.map.mark(&decl.at, &self.chain, "page input");
                        let feature = format!("<{ty} as Page>::FEATURE");
                        if let Some(page) = &scope.controller.page {
                            self.map.line(format!("const _: () = assert!(matches!({feature}, FeatureId::{page}), \"input unavailable on this page\");"));
                        } else {
                            self.map.line(format!("const _: FeatureId = {feature};"));
                        }
                    }
                    input.capability(ty, authority);
                    if let Some(value) = scope.controller.current.get_mut(name) {
                        value.capability(ty, authority);
                    }
                    continue;
                }
                Binding::Slot { optional } => {
                    if !optional
                        && !scope.slots.contains_key(name)
                        && scope.controller.instance != 0
                    {
                        return Err(decl.at.error(format!("missing slot '{name}'")));
                    }
                    continue;
                }
                Binding::Prop(ty, default) => {
                    if ty == "OptionAction" {
                        // An action is a reference to the supplied message. Keep
                        // the origin when forwarding it to sibling components.
                        if !self.pure || !scope.names.contains_key(name) {
                            return Err(decl
                                .at
                                .error("expected a supplied Action? in a pure layout"));
                        }
                        scope
                            .controller
                            .current
                            .insert(name.clone(), scope.names[name].clone());
                        continue;
                    }
                    let value = if let Some(value) = scope.names.get(name) {
                        value.clone()
                    } else if let Some(value) = default {
                        expression(value, &scope.names)?
                    } else {
                        return Err(decl.at.error(format!("missing prop '{name}'")));
                    };
                    if scalar(ty) != Kind::Native
                        && value.kind != Kind::Native
                        && scalar(ty) != value.kind
                        || (ty == "Field") != (value.kind == Kind::Field)
                    {
                        return Err(decl.at.error(format!("expected {ty} prop '{name}'")));
                    }
                    value
                }
                Binding::Derive(expr) if fields.contains(name.as_str()) => {
                    field(expr, &scope.names)?
                }
                Binding::Derive(expr) => expression(expr, &scope.names)?,
                Binding::State { retained, .. } => {
                    if self.pure && !self.controller.automatic {
                        return Err(decl.at.error("a generic layout cannot own component state"));
                    }
                    if *retained && scope.keyed {
                        return Err(decl.at.error("retained state in a dynamic list"));
                    }
                    if scope.keyed {
                        return Err(decl
                            .at
                            .error("repeated local state needs a keyed owner input"));
                    }
                    let value = self
                        .controller
                        .field(decl, &self.chain, &mut scope.controller)?;
                    scope.names.insert(name.clone(), value);
                    continue;
                }
                Binding::Event { optional, .. } => {
                    if !optional && !scope.controller.handlers.contains_key(name) {
                        return Err(decl.at.error(format!("missing handler '{name}'")));
                    }
                    continue;
                }
            };
            if let Binding::Derive(expr) = &decl.binding {
                // Reducers read through current owner inputs. Never retain a
                // view's computed display data in a message.
                let current = if code.kind == Kind::Field {
                    field(expr, &scope.controller.current)
                } else {
                    self.controller.binding(expr, &scope.controller)
                };
                if let Ok(current) = current {
                    scope.controller.current.insert(name.clone(), current);
                }
            } else {
                scope
                    .controller
                    .current
                    .entry(name.clone())
                    .or_insert_with(|| code.clone());
            }
            self.map.mark(&decl.at, &self.chain, "binding");
            let local = format!("v{}", self.next);
            self.next += 1;
            self.map.line(format!("let {local} = {};", code.code));
            scope.names.insert(
                name.clone(),
                Value {
                    code: local,
                    ..code
                },
            );
        }
        let scope = Rc::new(scope);
        self.nodes(&component.template.children, &scope)
    }

    /// Validate a component invocation, bind its inputs and slots and preserve caller-side
    /// expression ownership.
    fn call(&mut self, node: &'p Node, caller: &Rc<Scope<'p>>) -> Result<()> {
        let name = caller.component.names.get(&node.tag).ok_or_else(|| {
            node.at.error(format!(
                "component <{}> requires an explicit import",
                node.tag
            ))
        })?;
        let component = &self.project.components[name];
        let mut child = Scope::new(component);
        child.keyed = caller.keyed;
        child.controller.inherit(&caller.controller);
        for (name, expr) in &node.attrs {
            if let Some(part) = name.strip_prefix("part-class:") {
                if !component.parts.contains(part) {
                    return Err(expr.at.error(format!("unknown part '{part}'")));
                }
                child.parts.insert(part.into(), expr.literal()?.into());
            } else if let Some(event) = name.strip_prefix("on:") {
                let Some(Binding::Event { params, .. }) = component.template.binding(event) else {
                    return Err(expr.at.error(format!("unknown component event '{event}'")));
                };
                let handler = self.controller.handler(
                    expr,
                    params,
                    &caller.component.template,
                    &caller.controller,
                    &self.chain,
                )?;
                child.controller.handlers.insert(event.into(), handler);
            } else if matches!(
                component.template.binding(name),
                Some(Binding::Input { .. } | Binding::Prop(..))
            ) {
                let lower = if matches!(component.template.binding(name), Some(Binding::Prop(ty, _)) if ty == "Field")
                {
                    field
                } else {
                    expression
                };
                let mut argument = lower(expr, &caller.names)?;
                if let Some(preview) = &self.project.preview {
                    preview.text(expr, &mut argument);
                }
                if let Some(Binding::Input { ty: expected, .. }) = component.template.binding(name)
                {
                    let Term::Path(path) = &expr.term else {
                        return Err(expr.at.error("a capability must be borrowed by path"));
                    };
                    let root =
                        caller.controller.owners.get(&path[0]).ok_or_else(|| {
                            expr.at.error("an input requires an owner capability")
                        })?;
                    let supplied = caller.component.template.binding(&path[0]);
                    if path.len() == 1
                        && let Some(Binding::Input { ty: actual, .. }) = supplied
                        && actual != expected
                    {
                        return Err(expr
                            .at
                            .error(format!("expected {expected}, found {actual}")));
                    }
                    // Root inputs are checked at the mount signature. Also
                    // type-check projections, even when the callee only
                    // dispatches an operation and reads no display fields.
                    if path.len() != 1 || supplied.is_none() {
                        let local = format!("_capability{}", self.next);
                        self.next += 1;
                        self.map.mark(&expr.at, &self.chain, "capability");
                        self.map
                            .line(format!("let {local}: &{expected} = &({});", argument.code));
                        argument = Value::native(local);
                    }
                    let owner = if path.len() == 1 {
                        root.clone()
                    } else if caller.controller.page.is_some() {
                        expected.clone()
                    } else {
                        path.join("_")
                    };
                    child.controller.owners.insert(name.clone(), owner);
                } else if let Some(Binding::Prop(ty, _)) = component.template.binding(name) {
                    if matches!(
                        argument.projection,
                        Some(
                            crate::expression::Projection::Owner(_)
                                | crate::expression::Projection::Scoped
                        )
                    ) {
                        return Err(expr.at.error("a prop cannot borrow an owner capability"));
                    }
                    // A String supplied by the caller may be used more than
                    // once across siblings and nested slot content.
                    if scalar(ty) == Kind::Text && matches!(expr.term, Term::Path(_)) {
                        argument.check(Kind::Text, expr)?;
                        argument.code = format!("AsRef::<str>::as_ref(&({}))", argument.code);
                        argument.kind = Kind::Text;
                    }
                }
                let current = if argument.kind == Kind::Field {
                    field(expr, &caller.controller.current)
                } else {
                    self.controller.binding(expr, &caller.controller)
                };
                if let Ok(value) = current {
                    child.controller.current.insert(name.clone(), value);
                }
                child.names.insert(name.clone(), argument);
            } else {
                return Err(expr
                    .at
                    .error(format!("undeclared argument '{name}' on <{}>", node.tag)));
            }
        }
        let mut ordinary = Vec::new();
        for fill in &node.children {
            if fill.tag != "fill" {
                ordinary.push(fill);
                continue;
            }
            fill.only(&["name"])?;
            let name = fill.slot_name()?;
            if !matches!(component.template.binding(name), Some(Binding::Slot { .. }))
                || child.slots.contains_key(name)
            {
                return Err(fill.at.error(format!("unknown or repeated fill '{name}'")));
            }
            child.slots.insert(
                name.into(),
                Fill {
                    nodes: fill.children.iter().collect(),
                    caller: caller.clone(),
                    at: Some(&fill.at),
                },
            );
        }
        if !ordinary.is_empty() {
            if !matches!(
                component.template.binding("default"),
                Some(Binding::Slot { .. })
            ) || child.slots.contains_key("default")
            {
                return Err(node.at.error("absent or ambiguous default slot"));
            }
            child.slots.insert(
                "default".into(),
                Fill {
                    nodes: ordinary,
                    caller: caller.clone(),
                    at: None,
                },
            );
        }
        self.chain.push(node.at.clone());
        let result = self
            .component(child)
            .map_err(|e| format!("{e}\n    instantiated at {}", node.at));
        self.chain.pop();
        result
    }

    /// Expand a sequence of template nodes against a shared scope.
    fn nodes(&mut self, nodes: &'p [Node], scope: &Rc<Scope<'p>>) -> Result<()> {
        for node in nodes {
            self.node(node, scope)?;
        }
        Ok(())
    }

    /// Validate stack placement, count rendered children and emit keyed identities after flattening
    /// slots, branches and calls.
    fn key(&mut self, at: &Span, absolute: bool) -> Result<()> {
        if absolute && !self.layout.stack {
            return Err(at.error("an absolute child requires a relative parent"));
        }
        if self.layout.stack && (self.arity == Some(0)) == absolute {
            return Err(
                at.error("a stack requires one measured base followed by absolute children")
            );
        }
        // A component call, slot or conditional has no layout identity of
        // its own. Inlining and extracting it retain the same child keys.
        self.rendered += 1;
        if let Some(count) = &mut self.arity {
            *count += 1;
        }
        if let Some(keys) = &self.keys {
            let identity = match keys.as_slice() {
                [] => {
                    self.map.line(format!("keys.fixed({});", self.rendered));
                    return Ok(());
                }
                [one] => one.clone(),
                many => format!("({})", many.join(", ")),
            };
            self.map
                .line(format!("keys.push({}, {identity});", self.rendered));
        }
        Ok(())
    }

    /// Detect dynamic child structure through component calls, optional slots and supplied content.
    fn dynamic_child(&self, node: &Node, scope: &Scope<'p>) -> bool {
        self.project.dynamic(node, &scope.component.names)
            || (node.tag == "slot"
                && node.get("absolute").is_none()
                && node.slot_name().is_ok_and(|name| {
                    if (self.pure || node.get("message").is_some())
                        && scope.controller.instance == 0
                    {
                        matches!(
                            scope.component.template.binding(name),
                            Some(Binding::Slot { optional: true })
                        )
                    } else {
                        scope.slots.get(name).is_some_and(|fill| {
                            fill.nodes
                                .iter()
                                .any(|node| self.dynamic_child(node, &fill.caller))
                        })
                    }
                }))
    }

    /// Build a child layout with its own keys and arity, restoring the parent context on return.
    fn children(
        &mut self,
        node: &'p Node,
        scope: &Rc<Scope<'p>>,
        attrs: &Attributes<'_>,
    ) -> Result<String> {
        let tag = &node.tag;
        if let [slot] = node.children.as_slice()
            && slot.tag == "slot"
            && (slot.get("keyed").is_some() || slot.get("many").is_some())
        {
            let many = slot.get("many").is_some();
            if tag != "div"
                || scope.controller.instance != 0
                || scope.keyed
                || scope.controller.page.is_some()
                || (many && (!self.pure || attrs.layout.stack))
            {
                return Err(slot.at.error(if many {
                    "many requires a pure mounted row, column or grid"
                } else {
                    "a keyed slot needs a single column in the mounted layout"
                }));
            }
            let name = slot.slot_name()?;
            self.native_slots.push((name, false));
            let mut items = format!("slot_{name}");
            if self.controller.automatic {
                let forward = self.controller.forward(&scope.controller);
                items.push_str(&if many {
                    format!(".into_iter().map(|child| child.map(Action::{forward})).collect()")
                } else {
                    format!(".into_iter().map(|(key, child)| (key, child.map(Action::{forward})))")
                });
            }
            if many {
                self.map.mark(&slot.at, &self.chain, "native children");
                return Ok(format!(
                    "div(a, {items}.into_iter().map(flow::Item::native).collect())"
                ));
            }
            self.map.mark(&slot.at, &self.chain, "keyed slot");
            self.map.line(format!(
                "let rows = iced::widget::keyed_column({items}).spacing(a.style.gap);"
            ));
            return Ok("element::frame(a, rows.into())".to_owned());
        }
        if node.children.is_empty() {
            if attrs.layout.stack {
                return Err(node.at.error("a stack requires one measured base"));
            }
            return Ok(format!("{tag}(a, Vec::new())"));
        }
        let dynamic = tag == "div"
            && node
                .children
                .iter()
                .any(|child| self.dynamic_child(child, scope));
        let outer = std::mem::replace(&mut self.keys, dynamic.then(Vec::new));
        let outer_repeated = std::mem::take(&mut self.repeated);
        let slots_begin = self.native_slots.len();
        let first_child = self.rendered;
        let binding = if dynamic {
            "(children, keys)"
        } else {
            "children"
        };
        let start = self.map.line(format!("let {binding} = {{"));
        if dynamic {
            let component = node
                .at
                .file
                .rsplit('/')
                .next()
                .unwrap()
                .trim_end_matches(".studio.html");
            self.map
                .line(format!("let mut keys = keyed::Keys::new({component:?});"));
        }
        let declaration = self.map.line("");
        let outer_arity = self.arity.replace(0);
        let outer_layout = std::mem::replace(&mut self.layout, attrs.layout);
        let outer_alt = std::mem::replace(&mut self.button_alt, (tag == "button").then_some(None));
        let nested = std::mem::replace(&mut self.nested, true);
        self.nodes(&node.children, scope)?;
        self.nested = nested;
        let interaction = if let Some(expr) = node.get("interaction") {
            if self.arity != Some(1) {
                return Err(node
                    .at
                    .error("a native interaction takes one authored child"));
            }
            if !matches!(&expr.term, Term::Path(path)
                if matches!(path.as_slice(), [name]
                    if matches!(scope.component.template.binding(name), Some(Binding::Prop(ty, None)) if ty == "Interaction")))
            {
                return Err(expr.at.error("expected an Interaction prop"));
            }
            Some(expression(expr, &scope.names)?.code)
        } else {
            None
        };
        if tag == "button" && self.arity == Some(0) {
            return Err(node.at.error("a button needs content after slot expansion"));
        }
        if self.layout.stack && self.arity == Some(0) {
            return Err(node.at.error("a stack requires one measured base"));
        }
        let icon_label = self.button_alt.take().flatten();
        if icon_label.is_some() && self.arity != Some(1) {
            return Err(node.at.error("nonempty alt requires an icon-only button"));
        }
        self.button_alt = outer_alt;
        let single = self.arity == Some(1);
        let ty = format!("flow::Item<'_, {}>", self.message());
        self.bind_elements(declaration, &ty, single && !dynamic);
        self.arity = outer_arity;
        self.layout = outer_layout;
        self.keys = outer;
        let repeated = std::mem::replace(&mut self.repeated, outer_repeated);
        // A deeply expanded mount can contain hundreds of widget builders.
        // Give large subtrees their own stack frames so sibling temporaries
        // can reuse storage, including on unoptimized native builds.
        let end = if self.rendered - first_child >= 16 {
            self.map
                .revise(start, |_| format!("let {binding} = (|| {{"));
            "})();"
        } else {
            "};"
        };
        if dynamic {
            self.map.line(format!("(elements, keys) {end}"));
            if repeated {
                for (_, retained) in &mut self.native_slots[slots_begin..] {
                    *retained = true;
                }
            }
            let mode = if repeated { "mount" } else { "slots" };
            Ok(format!(
                "div_with(a, children, |layout| keys.{mode}(layout))"
            ))
        } else {
            let result = if single { "vec![child]" } else { "elements" };
            self.map.line(format!("{result} {end}"));
            if tag == "div"
                && let Some(region) = node.get("layout")
            {
                if attrs.layout.stack {
                    return Err(region.at.error("put the stack in the layout template"));
                }
                let index = self.layouts.index(region.literal()?).unwrap();
                return Ok(format!("layout::compose(a,{index},children)"));
            }
            if let Some(interaction) = interaction {
                if icon_label.is_some() {
                    return Err(node
                        .at
                        .error("a native interaction owns its accessible name"));
                }
                return Ok(format!(
                    "{interaction}(a.style.outer_width(), a.style.outer_height(), iced::widget::container(element::button_content(a.style, children)).constrain_content().padding(a.style.insets()).into())"
                ));
            }
            if let Some(alt) = icon_label {
                self.map.line(format!(
                    "let a = Attrs {{ accessible_name: Some({alt}), ..a }};"
                ));
            }
            if attrs.button_paint {
                self.map
                    .line("let children = element::button_content(a.style, children);");
                return Ok("element::painted_button(a, children, Some(button_paint))".into());
            }
            Ok(format!("{tag}(a, children)"))
        }
    }

    /// Expand one template node into checked Rust, preserving source markers and its control
    /// identity.
    fn node(&mut self, node: &'p Node, scope: &Rc<Scope<'p>>) -> Result<()> {
        self.expanded += 1;
        if self.expanded > resolve::MAX_EXPANSION || self.map.rust_bytes() > 16 << 20 {
            return Err(node.at.error("component expansion limit exceeded"));
        }
        self.map.mark(&node.at, &self.chain, &node.tag);
        let before = self.arity;
        let common = |index, previous, count| {
            if index == 0 || previous == count {
                count
            } else {
                None
            }
        };
        if matches!(node.tag.as_str(), "if" | "for" | "match" | "outlet") {
            if self.layout.stack && self.arity == Some(0) {
                return Err(node.at.error("the stack base must always be present"));
            }
            self.arity = None;
        }
        match node.tag.as_str() {
            "outlet" => {
                node.only(if self.pure { &["active"] } else { &[] })?;
                if !node.children.is_empty() {
                    return Err(node.at.error("outlet cannot have children"));
                }
                let (active, shell) = if self.pure {
                    (expression(node.need("active")?, &scope.names)?.code, None)
                } else {
                    let workspace = scope.component.template.declarations.iter()
                        .find(|d| matches!(&d.binding, Binding::Input { ty, .. } if ty == "Workspace"))
                        .ok_or_else(|| node.at.error("routes require a Workspace input"))?;
                    let shell = &scope.names[&workspace.name].code;
                    (format!("{shell}.active"), Some(shell))
                };
                self.map.line(format!("match {active} {{"));
                let mut arity = None;
                let mut branches = self.ids.alternatives();
                for (
                    index,
                    &resolve::Route {
                        node: route,
                        feature,
                        alias,
                        ..
                    },
                ) in self.routes.iter().enumerate()
                {
                    branches.next(&mut self.ids, true);
                    self.arity = before;
                    if scope.names.contains_key(alias) {
                        return Err(route.at.error("route alias shadows an existing binding"));
                    }
                    self.map.mark(&route.at, &self.chain, "page");
                    self.map.line(format!("FeatureId::{feature} => {{"));
                    let page_ref = match shell {
                        Some(shell) => format!("{shell}.{}()", snake(feature)),
                        None => format!("FeatureId::{feature}"),
                    };
                    let var = if self.pure {
                        self.map
                            .line(format!("const _PAGE: FeatureId = {page_ref};"));
                        "_PAGE".to_owned()
                    } else {
                        let var = format!("_page{}", self.next);
                        self.next += 1;
                        self.map.line(format!("let {var} = {page_ref};"));
                        var
                    };
                    let mut page = scope.as_ref().clone();
                    page.controller.page = Some(feature.to_owned());
                    page.controller
                        .guards
                        .push(format!("({active} == FeatureId::{feature})"));
                    page.names.insert(alias.into(), Value::native(var));
                    page.controller
                        .current
                        .insert(alias.into(), Value::native(page_ref));
                    page.controller.owners.insert(alias.into(), snake(feature));
                    self.chain.push(route.at.clone());
                    self.nodes(&route.children, &Rc::new(page))?;
                    self.chain.pop();
                    arity = common(index, arity, self.arity);
                    self.map.line("},");
                }
                branches.finish(&mut self.ids);
                self.arity = arity;
                self.map.line("}");
            }
            "match" => {
                node.only(&["value"])?;
                let target = expression(node.need("value")?, &scope.names)?;
                let mut cases = Vec::new();
                if node.children.is_empty() {
                    return Err(node.at.error("missing match cases"));
                }
                for case in &node.children {
                    case.only(&["value"])?;
                    if case.tag != "case" {
                        return Err(case.at.error("expected <case value={...}>"));
                    }
                    cases.push(match &case.need("value")?.term {
                        Term::Path(path) if path.iter().all(|s| identifier(s)) => path.clone(),
                        Term::Bool(value) => vec![value.to_string()],
                        Term::None => vec!["none".into()],
                        _ => return Err(case.at.error("expected enum or boolean case")),
                    });
                }
                let patterns = target.patterns(&cases, &node.at)?;
                self.map
                    .line(format!("{} match {} {{", patterns.check, target.code));
                let mut arity = None;
                let mut branches = self.ids.alternatives();
                for (index, (case, pattern)) in node.children.iter().zip(patterns.cases).enumerate()
                {
                    let reachable = match (target.known_bool(), &case.need("value")?.term) {
                        (Some(value), Term::Bool(arm)) => value == *arm,
                        _ => true,
                    };
                    branches.next(&mut self.ids, reachable);
                    self.arity = before;
                    self.map.mark(&case.at, &self.chain, "case");
                    self.map.line(format!("{pattern} => {{"));
                    let mut branch = scope.as_ref().clone();
                    target.narrow_case(&mut branch.names, &pattern);
                    if let Some(current) = self
                        .controller
                        .branch_value(node.need("value")?, &scope.controller)?
                    {
                        current.narrow_case(&mut branch.controller.current, &pattern);
                        branch
                            .controller
                            .guards
                            .push(format!("matches!({}, {pattern})", current.code));
                    }
                    self.nodes(&case.children, &Rc::new(branch))?;
                    arity = common(index, arity, self.arity);
                    self.map.line("},");
                }
                branches.finish(&mut self.ids);
                self.arity = arity;
                self.map.line(format!("{} }}", patterns.fallback));
            }
            "for" => {
                self.repeated = true;
                if self.pure {
                    return Err(node.at.error("a dynamic list requires an owning input"));
                }
                node.only(&["each", "as", "key"])?;
                let alias = node.literal("as")?;
                let source = node.need("each")?;
                let each = expression(source, &scope.names)?;
                let key = node.need("key")?;
                let mut inner = scope.as_ref().clone();
                inner.keyed = true;
                let row = format!("row{}", self.next);
                self.next += 1;
                inner.row(source, alias, row.clone())?;
                let parts = match &key.term {
                    Term::Call(path, args) if path == &["key"] && (2..=8).contains(&args.len()) => {
                        args.as_slice()
                    }
                    _ => std::slice::from_ref(key),
                };
                let mut segments = Vec::with_capacity(parts.len());
                for part in parts {
                    if !matches!(&part.term, Term::Path(path) if path[0] == alias) {
                        return Err(part.at.error("expected a row identity"));
                    }
                    let value = expression(part, &inner.names)?;
                    segments.push(format!("({}).to_owned()", value.code));
                }
                let key = if segments.len() == 1 {
                    segments.pop().unwrap()
                } else {
                    format!("({})", segments.join(", "))
                };
                let start = self
                    .map
                    .line(format!("for {row} in ({}).iter() {{", each.code));
                if self.controller.automatic {
                    inner.controller.row = start;
                    let mut value = Value::input(row);
                    value.reads.row = start;
                    inner.controller.current.insert(alias.into(), value);
                }
                if let Some(keys) = &mut self.keys {
                    self.row_keys.push(key.clone());
                    keys.push(key);
                } else {
                    return Err(node
                        .at
                        .error("list needs a parent layout for its keyed children"));
                }
                self.nodes(&node.children, &Rc::new(inner))?;
                if self.controller.automatic {
                    let projections = self.controller.projections(start);
                    self.map
                        .revise(start, |line| format!("{line} {projections}"));
                }
                self.keys.as_mut().unwrap().pop();
                self.row_keys.pop();
                self.map.line("}");
            }
            "slot" => {
                let name = node.slot_name()?;
                if node.get("many").is_some() {
                    return Err(node.at.error("many must be the only child of its div"));
                }
                let mapped = if let Some(handler) = node.get("on:message") {
                    if self.pure
                        || scope.keyed
                        || scope.controller.instance != 0
                        || scope.controller.page.is_some()
                    {
                        return Err(handler
                            .at
                            .error("a mapped native slot requires a mounted owner"));
                    }
                    let map = self.controller.change(
                        handler,
                        node.literal("message")?,
                        &scope.names,
                        &scope.component.template,
                        &scope.controller,
                        &self.chain,
                    )?;
                    self.map.mark(&handler.at, &self.chain, "slot message");
                    Some(map)
                } else {
                    None
                };
                if let Some(absolute) = node.get("absolute") {
                    if !self.pure
                        || scope.keyed
                        || scope.controller.instance != 0
                        || !self.layout.stack
                    {
                        return Err(absolute
                            .at
                            .error("an absolute native slot needs a mounted stack"));
                    }
                    self.key(&node.at, true)?;
                    let mut slot = format!(
                        "slot_{name}.unwrap_or_else(|| iced::widget::Space::new().width(0).height(0).into())"
                    );
                    if self.controller.automatic {
                        slot.push_str(&format!(
                            ".map(Action::{})",
                            self.controller.forward(&scope.controller)
                        ));
                    }
                    self.native(slot);
                    return Ok(());
                }
                if node.get("keyed").is_some() {
                    return Err(node
                        .at
                        .error("a keyed slot must be the only child of its column"));
                }
                if scope.controller.instance == 0
                    && (self.pure
                        || mapped.is_some()
                        || matches!(
                            scope.component.template.binding(name),
                            Some(Binding::Slot { optional: false })
                        ))
                {
                    if scope.keyed {
                        return Err(node.at.error("a mounted slot cannot repeat in a list"));
                    }
                    if let Some(feature) = &scope.controller.page {
                        self.key(&node.at, false)?;
                        let page = if self.pure {
                            "_PAGE".to_owned()
                        } else {
                            format!("FeatureId::{feature}")
                        };
                        self.map.mark(&node.at, &self.chain, "page slot");
                        self.native(format!(
                            "outlet.slot_{name}(crate::view::router::Slot::<{{ {page} as usize }}>)"
                        ));
                        return Ok(());
                    }
                    self.native_slots.push((name, false));
                    let mapped = mapped.or_else(|| {
                        self.controller.automatic.then(|| {
                            format!("Action::{}", self.controller.forward(&scope.controller))
                        })
                    });
                    if matches!(
                        scope.component.template.binding(name),
                        Some(Binding::Slot { optional: true })
                    ) {
                        if self.layout.stack {
                            return Err(node
                                .at
                                .error("put an optional stack slot inside an absolute child"));
                        }
                        self.arity = None;
                        if self.keys.is_some() {
                            self.map.line(format!("if slot_{name}.is_some() {{"));
                            self.key(&node.at, false)?;
                            self.map.line("}");
                        }
                        let mapping = mapped.map_or_else(String::new, |map| {
                            format!(".map(|child| child.map({map}))")
                        });
                        let item = if self.nested {
                            ".map(flow::Item::native)"
                        } else {
                            ""
                        };
                        self.map
                            .line(format!("elements.extend(slot_{name}{mapping}{item});"));
                    } else {
                        self.key(&node.at, false)?;
                        let mapping = mapped.map_or_else(String::new, |map| format!(".map({map})"));
                        self.native(format!("slot_{name}{mapping}"));
                    }
                } else if let Some(content) = scope.slots.get(name) {
                    let depth = self.chain.len();
                    self.chain.push(node.at.clone());
                    if let Some(at) = content.at {
                        self.chain.push(at.clone());
                    }
                    let mut fill = content.caller.as_ref().clone();
                    fill.controller.inherit(&scope.controller);
                    fill.keyed |= scope.keyed;
                    let fill = Rc::new(fill);
                    for child in &content.nodes {
                        self.node(child, &fill)?;
                    }
                    self.chain.truncate(depth);
                }
            }
            "if" => {
                let mut yes = scope.as_ref().clone();
                let mut no = yes.clone();
                let mut known = None;
                let condition = if node.get("let").is_some() {
                    node.only(&["let", "value"])?;
                    let alias = node.literal("let")?;
                    let source = node.need("value")?;
                    let value = expression(source, &scope.names)?;
                    value.check(Kind::Native, source)?;
                    let local = format!("_present{}", self.next);
                    self.next += 1;
                    yes.row(source, alias, local.clone())?;
                    let current = self.controller.binding(source, &scope.controller);
                    if let Some(current) = if self.controller.automatic {
                        Some(current?)
                    } else {
                        current.ok()
                    } {
                        let present = format!("({}).is_some()", current.code);
                        let test = self.controller.presence(&current, &scope.controller);
                        yes.controller.guards.push(test.clone());
                        if current.reads.view {
                            yes.controller.present.push(present);
                        }
                        no.controller.guards.push(if self.controller.automatic {
                            format!("!({test})")
                        } else {
                            format!("({}).is_none()", current.code)
                        });
                        yes.controller.current.insert(
                            alias.into(),
                            Value {
                                reads: current.reads,
                                ..Value::native(format!("({}).as_ref().unwrap()", current.code))
                            },
                        );
                    }
                    format!("let Some({local}) = &({})", value.code)
                } else {
                    node.only(&["test"])?;
                    let test = node.need("test")?;
                    for (branch, positive) in [(&mut yes, true), (&mut no, false)] {
                        branch.controller =
                            self.controller.guarded(&scope.controller, test, positive)?;
                        narrow(&mut branch.names, test, positive);
                    }
                    let condition = expression(test, &scope.names)?;
                    condition.check(Kind::Bool, test)?;
                    known = condition.known_bool();
                    condition.code
                };
                let yes = Rc::new(yes);
                self.map.line(format!("if {condition} {{"));
                self.arity = before;
                let mut other = None;
                let mut branches = self.ids.alternatives();
                branches.next(&mut self.ids, known != Some(false));
                for child in &node.children {
                    if other.is_some() {
                        return Err(child.at.error("<else> must be the last child of <if>"));
                    }
                    if child.tag == "else" {
                        child.only(&[])?;
                        branches.next(&mut self.ids, known != Some(true));
                        other = Some(self.arity);
                        self.arity = before;
                        self.map.line("} else {");
                        self.nodes(&child.children, &Rc::new(no.clone()))?;
                    } else {
                        self.node(child, &yes)?;
                    }
                }
                branches.finish(&mut self.ids);
                if self.arity != other.unwrap_or(before) {
                    self.arity = None;
                }
                self.map.line("}");
            }
            tag if tag.starts_with(char::is_uppercase) => self.call(node, scope)?,
            "#text" => {
                self.key(&node.at, false)?;
                let value = node.need("value")?;
                let content = fragment(value, self.caption(value, &scope.names)?);
                let attrs = self.defaults(node, "Text", false);
                let text = self.text_item(node, "text", "span(a, text)");
                self.element(format!("{{ let a = {attrs}; let text: iced::advanced::text::Fragment<'_> = {content}; {text} }}"));
            }
            tag => {
                let (content, input) = resolve::primitive(node)?;
                self.ids.record(node)?;
                self.map.line("{");
                let checkpoint = self.controller.checkpoint();
                let mut active;
                let scope = if self.controller.automatic {
                    active = scope.clone();
                    for (name, positive) in [
                        ("inert", false),
                        ("hidden", false),
                        ("suspend", false),
                        ("reveal", true),
                        ("disabled", false),
                    ] {
                        if let Some(expr) = node.get(name) {
                            self.controller.permission(
                                &mut Rc::make_mut(&mut active).controller,
                                expr,
                                positive,
                            )?;
                        }
                    }
                    &active
                } else {
                    scope
                };
                let attrs = self.attrs(node, scope, input)?;
                let mut painted;
                let scope = if self.controller.automatic && !attrs.visibility.is_empty() {
                    painted = scope.clone();
                    self.controller.visibility(
                        &mut Rc::make_mut(&mut painted).controller,
                        &attrs.visibility,
                    )?;
                    &painted
                } else {
                    scope
                };
                self.key(&node.at, attrs.layout.absolute)?;
                let code = match content {
                    Content::Children => self.children(node, scope, &attrs)?,
                    Content::Text => {
                        let mut values = Vec::new();
                        for child in &node.children {
                            if child.tag != "#text" {
                                return Err(child.at.error(format!("<{tag}> requires text")));
                            }
                            let expr = child.need("value")?;
                            let value = self.caption(expr, &scope.names)?;
                            values.push(if node.children.len() == 1 {
                                fragment(expr, value)
                            } else {
                                value.code
                            });
                        }
                        let text = match &values[..] {
                            [] => return Err(node.at.error(format!("<{tag}> requires text"))),
                            [_] => values.pop().unwrap(),
                            _ => format!(
                                "format!({:?}, {}).into()",
                                "{}".repeat(values.len()),
                                values.join(", ")
                            ),
                        };
                        self.map
                            .mark(&node.children[0].need("value")?.at, &self.chain, "element");
                        self.map.line(format!(
                            "let content: iced::advanced::text::Fragment<'_> = {text};"
                        ));
                        if tag == "label" {
                            let target = node.need("for")?;
                            let value = expression(target, &scope.names)?;
                            let association =
                                self.association(scope.controller.instance, &value.code);
                            let view = format!("label::view(a, content, {association})");
                            self.labels.push((target.at.clone(), association));
                            view
                        } else {
                            "span(a, content)".into()
                        }
                    }
                    Content::Empty => match tag {
                        "img" => {
                            let alt = node.need("alt")?;
                            if !matches!(&alt.term, Term::Text(s) if s.is_empty()) {
                                let target = self.button_alt.as_mut().ok_or_else(|| {
                                    node.at.error("nonempty alt requires an icon-only button")
                                })?;
                                let value = expression(alt, &scope.names)?;
                                value.check(Kind::Text, alt)?;
                                if target.replace(text(alt, value)).is_some() {
                                    return Err(alt
                                        .at
                                        .error("provide one accessible name per button"));
                                }
                            }
                            format!(
                                "img(a, {})",
                                expression(node.need("src")?, &scope.names)?.code
                            )
                        }
                        "progress" => format!(
                            "progress(a, {})",
                            expression(node.need("value")?, &scope.names)?.code
                        ),
                        "input" => {
                            self.input(node, scope, input.unwrap(), attrs.bound.as_deref())?
                        }
                        "select" => self.select(node, scope)?,
                        _ => format!("{tag}(a)"),
                    },
                };
                let needs_id = (node.get("id").is_some() || node.get("optional-id").is_some())
                    && (content == Content::Text || tag == "img");
                let needs_title = node.get("title").is_some() && tag != "button";
                let code = if needs_id || needs_title {
                    let mut take = |field: &str, needed| {
                        if needed {
                            let hint = if field == "title" {
                                ".map(|title| (title, a.style.tooltip))"
                            } else {
                                ""
                            };
                            self.map
                                .line(format!("let annotation_{field} = a.{field}.take(){hint};"));
                            format!("annotation_{field}")
                        } else {
                            "None".into()
                        }
                    };
                    let id = take("id", needs_id);
                    let title = take("title", needs_title);
                    let owner = if let Some(expr) = node.get("title-for") {
                        let value = text(expr, expression(expr, &scope.names)?);
                        format!("Some(({value}).into())")
                    } else {
                        "None".to_owned()
                    };
                    format!("element::annotate({code}, {id}, {title}, {owner})")
                } else {
                    code
                };
                let span = match content {
                    Content::Text => &node.children[0].need("value")?.at,
                    Content::Empty => node
                        .get("bind")
                        .or_else(|| node.get("src"))
                        .or_else(|| node.get("value"))
                        .map_or(&node.at, |expr| &expr.at),
                    Content::Children => &node.at,
                };
                self.map.mark(span, &self.chain, "element");
                let code = if attrs.motion {
                    self.map.line("let motion = motion::Effect::new(a.style);");
                    format!("motion.wrap({code})")
                } else {
                    code
                };
                let code = if let Some(key) = node.get("key") {
                    let key = expression(key, &scope.names)?.code;
                    format!("keyed::single({key}, {code})")
                } else {
                    code
                };
                let mut code = self.controller.checked_element(checkpoint, code);
                if matches!(tag, "select" | "input") {
                    let id = match node.get("id") {
                        Some(id) => Some(expression(id, &scope.names)?.code),
                        None => node
                            .get("bind")
                            .map(|binding| {
                                field(binding, &scope.names)
                                    .map(|field| format!("({}).id.to_string()", field.code))
                            })
                            .transpose()?,
                    };
                    if let Some(id) = id {
                        let capture = if self.nested {
                            "let box_style = a.style; "
                        } else {
                            ""
                        };
                        let line = self.map.line(format!("{capture}let control = {code};"));
                        // Resolve both halves while their lexical row keys are in scope.
                        let association = self.association(scope.controller.instance, &id);
                        self.inputs.entry(association).or_default().push(line);
                        code = if self.nested {
                            "flow::Item::new(box_style, control)".into()
                        } else {
                            "control".into()
                        };
                        self.element(code);
                        self.map.line("}");
                        return Ok(());
                    }
                }
                if content == Content::Text {
                    code = self.text_item(node, "content", &code);
                } else if self.nested {
                    code = format!("flow::Item::new(a.style, {code})");
                }
                self.element(code);
                self.map.line("}");
            }
        }
        Ok(())
    }

    /// Adapt a text fragment to the element representation required by the enclosing flow.
    fn text_item(&self, node: &Node, name: &str, element: &str) -> String {
        let item = format!("flow::Item::text(a.style, {name}.clone(), {element})");
        if !self.nested {
            format!("flow::standalone({item})")
        } else if node.preceded_by_space {
            format!("{item}.preceded_by_space()")
        } else {
            item
        }
    }

    /// Require a numeric expression and dereference borrowed field values when used directly.
    fn numeric(expr: &Expr, names: &Names) -> Result<String> {
        let value = expression(expr, names)?;
        value.check(Kind::Number, expr)?;
        if let Term::Path(path) = &expr.term
            && matches!(path.as_slice(), [name, member] if member == "value" && names.get(name).is_some_and(|v| v.kind == Kind::Field))
        {
            return Ok(format!("*({})", value.code));
        }
        Ok(value.code)
    }

    /// Build a selector from a declared list prop, resolving its row label and typed change
    /// handler.
    fn select(&mut self, node: &Node, scope: &Scope<'p>) -> Result<String> {
        let items = node.need("items")?;
        let Term::Path(parts) = &items.term else {
            return Err(items.at.error("select requires a list prop"));
        };
        let Some(Binding::Prop(ty, None)) = scope.component.template.binding(&parts[0]) else {
            return Err(items.at.error("select requires a list prop"));
        };
        let Some(ty) = ty.strip_prefix('[').and_then(|s| s.strip_suffix(']')) else {
            return Err(items.at.error("select requires a list prop"));
        };
        let ty = message_type(ty);
        let mut options = scope.clone();
        options.row(items, node.literal("as")?, "item".to_owned())?;
        let display = |expr: &Expr| Ok::<_, String>(text(expr, expression(expr, &options.names)?));
        let label = display(node.need("label")?)?;
        let items = expression(items, &scope.names)?.code;
        let selected = expression(node.need("selected")?, &scope.names)?.code;
        let change = self.controller.change(
            node.need("on:change")?,
            &ty,
            &scope.names,
            &scope.component.template,
            &scope.controller,
            &self.chain,
        )?;
        let mut code = format!(
            "{{ let list = iced::widget::pick_list(({selected}).clone(), {items}, |item: &{ty}| {label})"
        );
        if let Some(expr) = node.get("wheel") {
            code.push_str(&format!(
                ".wheel_selection({})",
                boolean(expr, &scope.names)?
            ));
        }
        if let Some(expr) = node.get("option-id") {
            code.push_str(&format!(".option_id(|item| ({}).into())", display(expr)?));
        }
        if let Some(expr) = node.get("placeholder") {
            let value = text(expr, expression(expr, &scope.names)?);
            code.push_str(&format!(".placeholder({value})"));
        }
        code.push_str(&format!("; select(a, list, {change}) }}"));
        Ok(code)
    }

    /// Resolve caption text and attach a preview text override when authoring support is enabled.
    fn caption(&self, expr: &Expr, names: &Names) -> Result<Value> {
        let mut v = expression(expr, names)?;
        if let Some(preview) = &self.project.preview {
            preview.text(expr, &mut v);
        }
        Ok(v)
    }

    /// Generate a typed input control using the optional settings field and its event wiring.
    fn input(
        &mut self,
        node: &Node,
        scope: &Scope<'p>,
        input: Input<'_>,
        bound: Option<&str>,
    ) -> Result<String> {
        let names = &scope.names;
        let binding = match input.edit {
            Edit::Bound {
                field: expr,
                cadence,
            } => {
                let code = match bound {
                    Some(name) => name.to_owned(),
                    None => field(expr, names)?.code,
                };
                Some((code, cadence))
            }
            _ => None,
        };
        let borrowed = |expr: &Expr| -> Result<String> {
            let mut value = expression(expr, names)?;
            if let Some(preview) = &self.project.preview {
                preview.text(expr, &mut value);
            }
            value.check(Kind::Text, expr)?;
            Ok(format!("AsRef::<str>::as_ref(&({}))", value.code))
        };
        if matches!(input.edit, Edit::ReadOnly(_)) {
            return Ok(format!(
                "readonly_text(a, {})",
                borrowed(node.need("value")?)?
            ));
        }
        if matches!(input.edit, Edit::Press) {
            let label = borrowed(node.need("label")?)?;
            let checked = boolean(node.need("checked")?, names)?;
            let ignored = self
                .controller
                .ignored(&node.at, &self.chain, &scope.controller)?;
            return Ok(format!(
                "radio_input(a, {label}, {checked}, Action::{ignored})"
            ));
        }
        let optional_number = |name: &str| -> Result<String> {
            match node.get(name) {
                Some(expr) => Ok(format!("Some({})", Self::numeric(expr, names)?)),
                None => Ok("None".into()),
            }
        };
        let bounds = || -> Result<String> {
            Ok(format!(
                "({}, {})",
                optional_number("min")?,
                optional_number("max")?
            ))
        };
        let option = match input.kind {
            InputKind::Checkbox => {
                let label = node.need("label")?;
                text(label, self.caption(label, names)?)
            }
            InputKind::Number => node
                .get("typed-only")
                .map(|expr| boolean(expr, names))
                .transpose()?
                .unwrap_or_else(|| "false".into()),
            InputKind::Text => node
                .get("placeholder")
                .map(borrowed)
                .transpose()?
                .unwrap_or_else(|| "\"\"".into()),
            InputKind::Range => String::new(),
            InputKind::Radio => unreachable!("radio uses press"),
        };
        if let Some((field, cadence)) = binding {
            let action = self
                .controller
                .field_input(&node.at, &self.chain, &scope.controller)?;
            let (call, option) = match input.kind {
                InputKind::Checkbox => ("checkbox_input", option),
                InputKind::Text => ("text_input", option),
                InputKind::Number => ("number_input", format!("{option}, {}", bounds()?)),
                InputKind::Range | InputKind::Radio => unreachable!("direct controls"),
            };
            return Ok(format!(
                "{call}(a, {field}, EditCadence::{}, {option}, Action::{action})",
                style::pascal(cadence)
            ));
        }
        let Edit::Change { constraint } = input.edit else {
            unreachable!()
        };
        let event = input.event_type(node)?;
        let change = self.controller.change(
            node.need("on:change")?,
            event,
            names,
            &scope.component.template,
            &scope.controller,
            &self.chain,
        )?;
        let mut optional_event = |expr: Option<&Expr>| match expr {
            Some(expr) => self.controller.event(
                expr,
                names,
                &scope.component.template,
                &scope.controller,
                &self.chain,
            ),
            None => Ok("None".into()),
        };
        match input.kind {
            InputKind::Checkbox => {
                let checked = boolean(node.need("checked")?, names)?;
                Ok(format!("checkbox(a, {option}, {checked}, {change})"))
            }
            InputKind::Text => {
                let submit = optional_event(node.get("on:submit"))?;
                let focus = optional_event(node.get("on:focus"))?;
                let value = borrowed(node.need("value")?)?;
                Ok(format!(
                    "editable_text(a, {value}, {option}, {submit}, {focus}, {change})"
                ))
            }
            InputKind::Number | InputKind::Range => {
                let submit = optional_event(node.get(if input.kind == InputKind::Range {
                    "on:release"
                } else {
                    "on:submit"
                }))?;
                let value = Self::numeric(node.need("value")?, names)?;
                if let Some(constraint) = constraint {
                    let constraint = expression(constraint, names)?;
                    return Ok(format!(
                        "constrained_input(a, {value}, {}, {option}, {}, {change})",
                        constraint.code,
                        bounds()?
                    ));
                }
                let min = Self::numeric(node.need("min")?, names)?;
                let max = Self::numeric(node.need("max")?, names)?;
                let step = optional_number("step")?;
                let range = format!("({min})..=({max})");
                if input.kind == InputKind::Range {
                    return Ok(format!(
                        "range_input(a, {value}, {range}, {step}, {submit}, {change})"
                    ));
                }
                let ignored = |name| {
                    node.get(name)
                        .map(|v| boolean(v, names))
                        .transpose()
                        .map(|v| v.unwrap_or_else(|| "false".to_owned()))
                };
                let scroll = ignored("ignore-scroll")?;
                let buttons = ignored("ignore-buttons")?;
                Ok(format!(
                    "scalar_input(a, {value}, {range}, {step}, {option}, ({scroll}, {buttons}), {submit}, {change})"
                ))
            }
            InputKind::Radio => unreachable!("radio uses press"),
        }
    }

    /// Choose initial attributes from the root, inherited parent style or compiled layout slot.
    fn defaults(&self, node: &Node, kind: &str, studio: bool) -> String {
        let style = if let Some((region, slot)) = self.layouts.slots.get(&node.at) {
            format!(
                "Style::initial(Tag::{kind}, &layout::inherited(a.style,{region},{slot}), {studio})"
            )
        } else if self.nested {
            format!("Style::initial(Tag::{kind}, &a.style, {studio})")
        } else {
            format!("Style::root(Tag::{kind}, {studio})")
        };
        format!(
            "Attrs::<{}> {{ style: {style}, ..Default::default() }}",
            self.message(),
        )
    }

    /// Resolve element attributes into generated styles, visibility checks and optional field
    /// binding.
    fn attrs(
        &mut self,
        node: &'p Node,
        scope: &Scope<'p>,
        input: Option<Input<'p>>,
    ) -> Result<Attributes<'p>> {
        let mut classes = Classes::new();
        let mut assignments = Vec::new();
        let mut paint = Vec::new();
        let tag = match input.map(|input| input.kind) {
            Some(InputKind::Text) => "text-input",
            Some(kind) => kind.name(),
            None => &node.tag,
        };
        for (attr, expr) in &node.attrs {
            let code = match attr.as_str() {
                "selected" if node.tag == "select" => continue,
                "columns" => {
                    let count = Self::numeric(expr, &scope.names)?;
                    paint.push((
                        &expr.at,
                        format!("a.style.columns = usize::max({count}, 1);"),
                    ));
                    continue;
                }
                "detail-after" => format!(
                    "a.style.detail_after = Some({});",
                    Self::numeric(expr, &scope.names)?
                ),
                "class" | "part" => {
                    let text = if attr == "part" {
                        scope.parts.get(expr.literal()?).map_or("", String::as_str)
                    } else {
                        expr.literal()?
                    };
                    for class in text.split_whitespace() {
                        if !style::class_name(class) {
                            return Err(expr.at.error(format!("invalid class '{class}'")));
                        }
                        classes.insert(class.to_owned(), None);
                    }
                    continue;
                }
                "id" | "title" | "hint-for" | "return-focus" => {
                    let value = expression(expr, &scope.names)?;
                    format!(
                        "a.{} = Some({});",
                        attr.replace('-', "_"),
                        text(expr, value)
                    )
                }
                "optional-id" => {
                    let value = expression(expr, &scope.names)?;
                    format!("a.id = ({}).as_ref().map(|id| id.to_string());", value.code)
                }
                "inert" | "suspend" | "hidden" => format!(
                    "a.cover = Some((Cover::{}, {}));",
                    style::pascal(attr),
                    boolean(expr, &scope.names)?
                ),
                "reveal" => format!("a.{attr} = Some({});", boolean(expr, &scope.names)?),
                "remember" => format!(
                    "a.remember = Some({});",
                    expression(expr, &scope.names)?.code
                ),
                "selected" | "disabled" | "busy" | "invalid" | "focusable" | "animate-resize"
                | "opaque" => {
                    format!(
                        "a.{} = {};",
                        attr.replace('-', "_"),
                        boolean(expr, &scope.names)?
                    )
                }
                key if resolve::DIMENSIONS.contains(&key) => {
                    let mut number = Self::numeric(expr, &scope.names)?;
                    if matches!(&expr.term, Term::Number(n) if !n.contains('.')) {
                        number.push_str(".0");
                    }
                    if matches!(key, "width" | "height") {
                        number = format!("iced::Length::Fixed({number})");
                        if self.layouts.sites.contains_key(&node.at) {
                            paint.push((&expr.at, format!("a.style.{key}_fraction = 0.;")));
                        }
                    }
                    paint.push((
                        &expr.at,
                        format!("a.style.{} = {number};", key.replace('-', "_")),
                    ));
                    continue;
                }
                key if key.starts_with("class:") => {
                    let test = boolean(expr, &scope.names)?;
                    classes.entry(key[6..].into()).or_insert(Some(test));
                    continue;
                }
                key if key.starts_with("paint:") => {
                    let value = expression(expr, &scope.names)?;
                    let field = &key[6..];
                    let color = if node.tag == "button" {
                        // Capture only presence for the button's draw-time cascade.
                        assignments.push((
                            &expr.at,
                            format!(
                                "let data_{field} = data_paint({}); let _has_data_{field} = data_{field}.is_some();",
                                value.code
                            ),
                        ));
                        format!("data_{field}")
                    } else {
                        format!("data_paint({})", value.code)
                    };
                    paint.push((
                        &expr.at,
                        format!(
                            "if let Some(value) = {color} {{ a.style.paint.{field} = value; }}"
                        ),
                    ));
                    continue;
                }
                "on:change" | "on:submit" | "on:release" | "on:focus" => continue,
                key if key.starts_with("on:") => {
                    if key == "on:escape" {
                        assignments.push((&expr.at, "a.handles_escape = true;".to_owned()));
                    }
                    // An optional typed message is forwarded through pure
                    // layout components without allocating a local controller.
                    let action = if self.pure
                        && let Term::Path(path) = &expr.term
                        && let [name] = path.as_slice()
                        && matches!(scope.component.template.binding(name), Some(Binding::Prop(ty, None)) if ty == "OptionAction")
                    {
                        let mut message = format!("{}.clone()", scope.names[name].code);
                        if self.controller.automatic {
                            message.push_str(&format!(
                                ".map(Action::{})",
                                self.controller.forward(&scope.controller)
                            ));
                        }
                        message
                    } else {
                        self.controller.event(
                            expr,
                            &scope.names,
                            &scope.component.template,
                            &scope.controller,
                            &self.chain,
                        )?
                    };
                    format!("a.{} = {action};", &key[3..])
                }
                _ => continue,
            };
            assignments.push((&expr.at, code));
        }
        let cascade = style::cascade(
            self.project.styles.iter().chain(&scope.component.styles),
            &classes,
            node,
            input,
            self.layout,
        )?;
        // Read the fully resolved outer style before the child's attributes
        // shadow it. Only a statically definite axis can supply this basis.
        for (index, axis, dim) in [(0, "width", "x"), (1, "height", "y")] {
            if let Some(at) = cascade.parent[index] {
                self.map.mark(at, &self.chain, "percentage basis");
                self.map.line(format!(
                    "let extent = match a.style.{axis} {{ iced::Length::Fixed(px) => px, _ => 0. }}; \
                    let extent = extent.clamp(a.style.min_{axis}, a.style.max_{axis}.max(a.style.min_{axis})); \
                    let inner_{axis} = if a.style.border_box {{ (extent - a.style.insets().{dim}()).max(0.0) }} else {{ extent }};"
                ));
            }
        }
        let mut bound = None;
        let target = self.layouts.sites.get(&node.at);
        if cascade.reads_disabled || target.is_some() {
            if node.tag == "button" || matches!(input.map(|input| input.edit), Some(Edit::Press)) {
                assignments.push((&node.at, "a.disabled |= a.press.is_none();".to_owned()));
            } else if let Some(Edit::Bound { field: expr, .. }) = input.map(|input| input.edit) {
                let field = field(expr, &scope.names)?;
                assignments.push((&expr.at, format!("let input_field = {};", field.code)));
                assignments.push((&expr.at, "a.disabled |= !input_field.editable;".to_owned()));
                bound = Some("input_field".to_owned());
            }
        }
        assignments.extend(cascade.lines);
        if let Some(&index) = target {
            let mut mask = 0u64;
            let mut tests = String::new();
            for (bit, &name) in self.layouts.classes(index).iter().enumerate() {
                match classes.get(name) {
                    Some(None) => mask |= 1 << bit,
                    Some(Some(test)) => tests.push_str(&format!(" | (u64::from({test}) << {bit})")),
                    None => {}
                }
            }
            assignments.push((
                &node.at,
                format!("layout::apply(&mut a,{index},{mask}u64{tests});"),
            ));
        }
        assignments.extend(paint);
        let mutable = if assignments.is_empty() { "" } else { "mut " };
        let defaults = self.defaults(node, &style::pascal(tag), cascade.studio_control);
        self.map.line(format!("let {mutable}a = {defaults};"));
        for (at, line) in assignments {
            self.map.mark(at, &self.chain, "attribute");
            self.map.line(line);
        }
        Ok(Attributes {
            visibility: cascade.visibility,
            motion: cascade.motion,
            button_paint: cascade.button_paint,
            layout: cascade.layout,
            bound,
        })
    }
}
