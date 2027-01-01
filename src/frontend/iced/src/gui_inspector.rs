//! Opt-in, on-demand Iced operation tree. No work is collected during redraws.
pub(crate) mod parity;
use iced::advanced::widget::{Id, Operation, operation};
use iced::{Rectangle, Subscription, Task, Vector};

/// Requests and results exchanged between the inspector subscription and application reducer.
#[derive(Debug, Clone)]
pub enum Message {
    /// Begin a widget traversal for the requesting client.
    Inspect(
        /// Request identifier echoed when the operation completes.
        u32,
    ),
    /// Deliver the tree captured by an Iced operation.
    Layout(
        /// Identifier retained from the initiating request.
        u32,
        /// Bounded traversal result ready for serialization.
        Snapshot,
    ),
}

/// One observed widget with geometry in logical coordinates.
#[derive(Debug, Clone)]
pub struct Node {
    /// Index of the enclosing recorded node, absent at the root.
    parent: Option<usize>,
    /// Operation category identifying the observed widget role.
    kind: &'static str,
    /// String form of the widget ID when available.
    id: Option<String>,
    /// Full rectangle after applying ancestor scroll offsets.
    bounds: Rectangle,
    /// Intersection with ancestor clips, absent when fully clipped.
    visible: Option<Rectangle>,
    /// Bounded display text or accessible name, excluding input contents.
    text: Option<String>,
    /// Observed focus state for focusable operations.
    focused: Option<bool>,
    /// Content translation reported by a scrollable.
    scroll: Option<Vector>,
}
/// Ordered control tree with explicit indication of omitted entries.
#[derive(Debug, Clone, Default)]
pub struct Snapshot {
    /// Nodes in traversal order, with parents referenced by index.
    nodes: Vec<Node>,
    /// Whether capture reached its node limit and skipped further records.
    truncated: bool,
}

#[cfg(test)]
impl Snapshot {
    pub(crate) fn inspect<M>(
        mut element: crate::fluent_theme::Element<'_, M>,
        renderer: &iced::Renderer,
        maximum: iced::Size,
    ) -> Self {
        use iced::advanced::{Layout, layout, widget};
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        let measured = element.as_widget_mut().layout(
            &mut tree,
            renderer,
            &layout::Limits::new(iced::Size::ZERO, maximum),
        );
        let mut inspect = Inspect::default();
        element.as_widget_mut().operate(
            &mut tree,
            Layout::new(&measured),
            renderer,
            &mut operation::black_box(&mut inspect),
        );
        if let Some(overlay) = element.as_widget_mut().overlay(
            &mut tree,
            Layout::new(&measured),
            renderer,
            &iced::Rectangle::with_size(maximum),
            iced::Vector::ZERO,
        ) {
            let mut overlay = iced::advanced::overlay::Nested::new(overlay);
            let node = overlay.layout(renderer, maximum);
            overlay.operate(
                Layout::new(&node),
                renderer,
                &mut operation::black_box(&mut inspect),
            );
        }
        assert!(!inspect.snapshot.truncated);
        inspect.snapshot
    }

    pub(crate) fn texts(&self) -> impl Iterator<Item = &str> {
        self.nodes
            .iter()
            .filter(|node| node.kind == "text")
            .filter_map(|node| node.text.as_deref())
    }

    pub(crate) fn first_text(&self) -> Option<&str> {
        self.texts().next()
    }

    pub(crate) fn focusable_ids(&self) -> Vec<String> {
        self.nodes
            .iter()
            .filter(|n| n.kind == "focusable")
            .filter_map(|n| n.id.clone())
            .collect()
    }

    fn has_ancestor(&self, node: &Node, ancestor: &str) -> bool {
        let mut parent = node.parent;
        while let Some(index) = parent {
            let entry = &self.nodes[index];
            if entry.id.as_deref() == Some(ancestor) {
                return true;
            }
            parent = entry.parent;
        }
        false
    }

    pub(crate) fn within(&self, child: &str, ancestor: &str) -> bool {
        self.nodes
            .iter()
            .any(|node| node.id.as_deref() == Some(child) && self.has_ancestor(node, ancestor))
    }

    fn first_text_under(&self, ancestor: &str) -> Option<&Node> {
        self.nodes
            .iter()
            .find(|node| node.kind == "text" && self.has_ancestor(node, ancestor))
    }

    pub(crate) fn text_under(&self, ancestor: &str) -> Option<&str> {
        self.first_text_under(ancestor)?.text.as_deref()
    }

    pub(crate) fn visible_text_bounds(&self, ancestor: &str) -> Option<Rectangle> {
        self.first_text_under(ancestor)?.visible
    }

    pub(crate) fn region_width(&self, id: &str) -> Option<f32> {
        self.nodes
            .iter()
            .find(|node| node.kind == "container" && node.id.as_deref() == Some(id))
            .map(|node| node.bounds.width)
    }

    pub(crate) fn region_order<'a>(&self, regions: &[&'a str]) -> Vec<&'a str> {
        self.nodes
            .iter()
            .filter(|node| node.kind == "container")
            .filter_map(|node| {
                let id = node.id.as_deref()?;
                regions.iter().copied().find(|&region| region == id)
            })
            .collect()
    }

    pub(crate) fn private_field_bounds(&self, id: Option<&str>) -> Option<Rectangle> {
        let node = self
            .nodes
            .iter()
            .find(|node| node.kind == "text_input" && node.id.as_deref() == id)?;
        assert!(
            node.text.is_none(),
            "inspection must not expose the field value"
        );
        Some(node.bounds)
    }
}

/// Iced operation tracking parentage, translation and clipping during capture.
#[derive(Default)]
struct Inspect {
    /// Accumulated records returned at the end of the traversal.
    snapshot: Snapshot,
    /// Enclosing node for the current traversal scope.
    parent: Option<usize>,
    /// Recorded node to adopt as parent on the next descent.
    pending_parent: Option<usize>,
    /// Combined ancestor scroll offset applied to current geometry.
    translation: Vector,
    /// Additional offset to apply when entering the next child scope.
    pending_translation: Vector,
    /// Intersection of scrollable bounds inherited from ancestors.
    clip: Option<Rectangle>,
    /// Additional viewport to intersect on the next descent.
    pending_clip: Option<Rectangle>,
}
impl Inspect {
    /// Record translated and clipped geometry up to 20,000 nodes and return its index if retained.
    fn record(&mut self, kind: &'static str, id: Option<&Id>, bounds: Rectangle) -> Option<usize> {
        if self.snapshot.nodes.len() == 20_000 {
            self.snapshot.truncated = true;
            return None;
        }
        let bounds = Rectangle {
            x: bounds.x - self.translation.x,
            y: bounds.y - self.translation.y,
            ..bounds
        };
        let index = self.snapshot.nodes.len();
        self.snapshot.nodes.push(Node {
            parent: self.parent,
            kind,
            id: id.map(ToString::to_string),
            bounds,
            visible: self
                .clip
                .map_or(Some(bounds), |clip| clip.intersection(&bounds)),
            text: None,
            focused: None,
            scroll: None,
        });
        Some(index)
    }
}
impl Operation<Snapshot> for Inspect {
    /// Apply pending child context for one subtree and restore ancestor state afterward.
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation<Snapshot>)) {
        let parent = self.parent;
        let translation = self.translation;
        let clip = self.clip;
        if let Some(next) = self.pending_parent.take() {
            self.parent = Some(next);
        }
        self.translation += std::mem::take(&mut self.pending_translation);
        if let Some(next) = self.pending_clip.take() {
            self.clip =
                Some(clip.map_or(next, |clip| clip.intersection(&next).unwrap_or_default()));
        }
        operate(self);
        self.parent = parent;
        self.translation = translation;
        self.clip = clip;
        self.pending_parent = None;
        self.pending_translation = Vector::ZERO;
        self.pending_clip = None;
    }
    /// Record a container as the parent for the next nested traversal.
    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        self.pending_parent = self.record("container", id, bounds);
    }
    /// Capture scrolling geometry and stage its translation and clip for descendants.
    fn scrollable(
        &mut self,
        id: Option<&Id>,
        bounds: Rectangle,
        _content: Rectangle,
        translation: Vector,
        _state: &mut dyn operation::Scrollable,
    ) {
        self.pending_parent = self.record("scrollable", id, bounds);
        if let Some(i) = self.pending_parent {
            self.snapshot.nodes[i].scroll = Some(translation);
            self.pending_clip = Some(self.snapshot.nodes[i].bounds);
        }
        self.pending_translation += translation;
    }
    /// Retain up to 4,096 characters of display text alongside the node's bounds.
    fn text(&mut self, id: Option<&Id>, bounds: Rectangle, text: &str) {
        if let Some(i) = self.record("text", id, bounds) {
            self.snapshot.nodes[i].text = Some(text.chars().take(4096).collect());
        }
    }
    /// Record accessible names, focus or input geometry while withholding entered values.
    fn field(&mut self, id: Option<&Id>, bounds: Rectangle, field: operation::Field<'_>) {
        match field {
            // Interior targets belong to the existing field and have no independent identity.
            operation::Field::InputArea(_) => {}
            operation::Field::AccessibleName(name) => {
                if let Some(i) = self.record("accessible_name", id, bounds) {
                    self.snapshot.nodes[i].text = Some(name.chars().take(4096).collect());
                }
            }
            operation::Field::TextInput(_) => {
                // Field values may be passwords; expose only their geometry.
                self.record("text_input", id, bounds);
            }
            operation::Field::Focusable(state) => {
                if let Some(i) = self.record("focusable", id, bounds) {
                    self.snapshot.nodes[i].focused = Some(state.is_focused());
                }
            }
        }
    }
    /// Record custom widget geometry without inspecting private state.
    fn custom(&mut self, id: Option<&Id>, bounds: Rectangle, _state: &mut dyn std::any::Any) {
        self.record("custom", id, bounds);
    }
    /// Return an owned snapshot of the accumulated traversal.
    fn finish(&self) -> operation::Outcome<Snapshot> {
        operation::Outcome::Some(self.snapshot.clone())
    }
}

/// Schedule inspection or deliver its result with application scale and interaction revision.
pub fn update(
    message: Message,
    scale: f32,
    revision: u64,
    model: &crate::view_model::ApplicationModel,
) -> Task<Message> {
    match message {
        Message::Inspect(id) => {
            #[cfg(target_arch = "wasm32")]
            observe(id, "widget operation");
            iced::advanced::widget::operate(Inspect::default())
                .map(move |snapshot| Message::Layout(id, snapshot))
        }
        Message::Layout(id, snapshot) => {
            #[cfg(target_arch = "wasm32")]
            observe(id, "layout serialization");
            deliver(id, snapshot, scale, revision, model);
            Task::none()
        }
    }
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/gui_inspector.mjs")]
unsafe extern "C" {
    //// Register the browser callback used to deliver inspection request IDs.
    fn install(callback: &js_sys::Function);
    //// Remove the browser bridge and cancel its pending request.
    fn uninstall();
    //// Report delivery progress to the requesting browser operation.
    fn observe(id: u32, stage: &str);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = wantsNodes)]
    //// Ask the browser whether to serialize the widget tree for this request.
    fn wants_nodes(id: u32) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = wantsProducts)]
    //// Ask whether to collect application and Studio product observations.
    fn wants_products(id: u32) -> bool;
    //// Return serialized observations and layout metadata to the waiting browser request.
    fn complete(
        id: u32,
        nodes: &js_sys::Array,
        truncated: bool,
        scale: f32,
        revision: &str,
        products: wasm_bindgen::JsValue,
    );
}
/// Serialize only the requested nodes and product observations and complete the browser operation.
#[cfg(target_arch = "wasm32")]
fn deliver(
    id: u32,
    snapshot: Snapshot,
    scale: f32,
    revision: u64,
    model: &crate::view_model::ApplicationModel,
) {
    use wasm_bindgen::JsValue;
    let nodes = js_sys::Array::new();
    if wants_nodes(id) {
        for node in snapshot.nodes {
            let item = js_sys::Object::new();
            let set = |name: &str, value: JsValue| {
                let _ = js_sys::Reflect::set(&item, &name.into(), &value);
            };
            let rect = |r: Rectangle| {
                js_sys::Array::of4(&r.x.into(), &r.y.into(), &r.width.into(), &r.height.into())
            };
            set(
                "parent",
                node.parent
                    .map_or(JsValue::NULL, |p| JsValue::from(p as u32)),
            );
            set("kind", node.kind.into());
            set("id", node.id.map_or(JsValue::NULL, Into::into));
            set("bounds", rect(node.bounds).into());
            set(
                "visible",
                node.visible.map_or(JsValue::NULL, |r| rect(r).into()),
            );
            set("text", node.text.map_or(JsValue::NULL, Into::into));
            set("focused", node.focused.map_or(JsValue::NULL, Into::into));
            set(
                "scroll",
                node.scroll.map_or(JsValue::NULL, |v| {
                    js_sys::Array::of2(&v.x.into(), &v.y.into()).into()
                }),
            );
            nodes.push(&item);
        }
    }
    let products = if wants_products(id) {
        let products = crate::integration_control::inspected_products(model);
        parity::attach(&products, model);
        products.into()
    } else {
        JsValue::UNDEFINED
    };
    complete(
        id,
        &nodes,
        snapshot.truncated,
        scale,
        &revision.to_string(),
        products,
    );
}
/// Consume traversal output in native builds without requiring a browser bridge.
#[cfg(not(target_arch = "wasm32"))]
fn deliver(
    _id: u32,
    snapshot: Snapshot,
    _scale: f32,
    _revision: u64,
    _model: &crate::view_model::ApplicationModel,
) {
    // The native test build exercises traversal without a browser bridge.
    for node in snapshot.nodes {
        let _ = (
            node.parent,
            node.kind,
            node.id,
            node.bounds,
            node.visible,
            node.text,
            node.focused,
            node.scroll,
        );
    }
}
/// Subscribe to valid browser request IDs and remove the bridge when the stream closes.
#[cfg(target_arch = "wasm32")]
pub fn subscription(enabled: bool) -> Subscription<Message> {
    use iced::futures::{SinkExt, StreamExt};
    use wasm_bindgen::{JsCast, JsValue, closure::Closure};
    if !enabled {
        return Subscription::none();
    }
    Subscription::run(|| {
        iced::stream::channel(1, async |mut output| {
            let (sender, mut receiver) = iced::futures::channel::mpsc::unbounded();
            let callback = Closure::<dyn FnMut(JsValue)>::new(move |value: JsValue| {
                let Some(id) = value.as_f64().filter(|id| {
                    id.is_finite() && id.fract() == 0.0 && *id >= 0.0 && *id <= f64::from(u32::MAX)
                }) else {
                    return;
                };
                let id = id as u32;
                observe(id, "subscription callback");
                if sender.unbounded_send(id).is_err() {
                    observe(id, "subscription closed");
                }
            });
            /// Lifetime guard for the browser callback registration.
            struct Registration;
            impl Drop for Registration {
                /// Uninstall the inspector bridge when the subscription is released.
                fn drop(&mut self) {
                    uninstall();
                }
            }
            install(callback.as_ref().unchecked_ref());
            let _registration = Registration;
            while let Some(id) = receiver.next().await {
                observe(id, "subscription delivery");
                if output.send(Message::Inspect(id)).await.is_err() {
                    observe(id, "application stream closed");
                    break;
                }
                observe(id, "application queue");
            }
            drop(callback);
        })
    })
}
/// Return an empty subscription outside WebAssembly.
#[cfg(not(target_arch = "wasm32"))]
pub fn subscription(_enabled: bool) -> Subscription<Message> {
    Subscription::none()
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn inspection_preserves_ids_and_scroll_clipping_without_mutation() {
        let mut operation = Inspect::default();
        let viewport = Rectangle {
            x: 10.,
            y: 20.,
            width: 100.,
            height: 80.,
        };
        operation.container(Some(&Id::new("page")), viewport);
        operation.pending_translation = Vector::new(0., 30.);
        operation.pending_clip = Some(viewport);
        operation.traverse(&mut |child| {
            child.text(
                Some(&Id::new("label")),
                Rectangle { y: 40., ..viewport },
                "Confidence",
            );
        });
        let node = &operation.snapshot.nodes[1];
        assert_eq!(node.parent, Some(0));
        assert_eq!(node.id.as_deref(), Some("label"));
        assert_eq!(node.text.as_deref(), Some("Confidence"));
        assert_eq!(node.bounds.y, 10.);
        assert_eq!(node.visible.unwrap().y, 20.);
        assert_eq!(node.visible.unwrap().height, 70.);
        assert_eq!(operation.translation, Vector::ZERO);
        let model = crate::view_model::ApplicationModel::default();
        drop(update(Message::Inspect(1), 1., 0, &model));
    }
}
