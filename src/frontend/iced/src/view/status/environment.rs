use crate::view::modal::Surface;

#[cfg(target_arch = "wasm32")]
thread_local! {
    //// Browser-thread channel carrying accessible activations and environment changes to Iced.
    static ACCESSIBLE_OUTPUT: std::cell::RefCell<Option<iced::futures::channel::mpsc::UnboundedSender<super::Message>>> = const { std::cell::RefCell::new(None) };
    //// Retained browser representation of Status controls for this UI thread.
    static ACCESSIBLE_TREE: std::cell::RefCell<AccessibleTree> = std::cell::RefCell::new(AccessibleTree::default());
}
/// Keeps browser event callbacks alive for the lifetime of the subscription.
#[cfg(target_arch = "wasm32")]
struct Listener {
    /// Document observed for page visibility changes.
    document: web_sys::Document,
    /// Optional media query observing the user's reduced-motion setting.
    media: Option<web_sys::MediaQueryList>,
    /// Shared callback invoked when visibility or motion preference changes.
    callback: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::Event)>,
}
#[cfg(target_arch = "wasm32")]
impl Drop for Listener {
    /// Remove listeners and release the accessibility channel and tree when the subscription ends.
    fn drop(&mut self) {
        use wasm_bindgen::JsCast;
        let _ = self.document.remove_event_listener_with_callback(
            "visibilitychange",
            self.callback.as_ref().unchecked_ref(),
        );
        if let Some(media) = &self.media {
            let _ = media.remove_event_listener_with_callback(
                "change",
                self.callback.as_ref().unchecked_ref(),
            );
        }
        ACCESSIBLE_OUTPUT.with(|output| *output.borrow_mut() = None);
        ACCESSIBLE_TREE.with(|tree| *tree.borrow_mut() = AccessibleTree::default());
    }
}
/// Reports document visibility and the user's motion preference.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct State {
    /// Whether the document is currently visible.
    pub visible: bool,
    /// Whether animation should be reduced to a static alert.
    pub reduced_motion: bool,
}
impl Default for State {
    /// Assume a visible document with normal motion before browser observations.
    fn default() -> Self {
        Self {
            visible: true,
            reduced_motion: false,
        }
    }
}
/// Provide an empty subscription on targets without the browser integration.
#[cfg(not(target_arch = "wasm32"))]
pub fn subscription() -> iced::Subscription<super::Message> {
    iced::Subscription::none()
}
/// Publish initial browser conditions and forward changes and accessible activations until
/// unsubscribed.
#[cfg(target_arch = "wasm32")]
pub fn subscription() -> iced::Subscription<super::Message> {
    use iced::futures::{SinkExt, StreamExt};
    use wasm_bindgen::{JsCast, closure::Closure};
    iced::Subscription::run(|| {
        iced::stream::channel(4, async |mut output| {
            let Some(window) = web_sys::window() else {
                return;
            };
            let Some(document) = window.document() else {
                return;
            };
            let media = window
                .match_media("(prefers-reduced-motion: reduce)")
                .ok()
                .flatten();
            let (sender, mut receiver) = iced::futures::channel::mpsc::unbounded();
            let read = || State {
                visible: !document.hidden(),
                reduced_motion: media.as_ref().is_some_and(|media| media.matches()),
            };
            let _ = output.send(super::Message::Environment(read())).await;
            ACCESSIBLE_OUTPUT.with(|output| *output.borrow_mut() = Some(sender.clone()));
            let event_document = document.clone();
            let event_media = media.clone();
            let callback = Closure::<dyn FnMut(web_sys::Event)>::new(move |_| {
                let _ = sender.unbounded_send(super::Message::Environment(State {
                    visible: !event_document.hidden(),
                    reduced_motion: event_media.as_ref().is_some_and(|media| media.matches()),
                }));
            });
            let _ = document.add_event_listener_with_callback(
                "visibilitychange",
                callback.as_ref().unchecked_ref(),
            );
            if let Some(media) = &media {
                let _ = media
                    .add_event_listener_with_callback("change", callback.as_ref().unchecked_ref());
            }
            let _listener = Listener {
                document,
                media,
                callback,
            };
            while let Some(message) = receiver.next().await {
                if output.send(message).await.is_err() {
                    break;
                }
            }
        })
    })
}

/// Leave browser accessibility synchronization inactive on non-WebAssembly targets.
#[cfg(not(target_arch = "wasm32"))]
pub(crate) fn sync(
    _component: &super::Component,
    _notices: &crate::view_model::notices::NoticeStore,
    _surface: Surface,
) {
}

/// Retains a semantic button and callback even while a closed popup detaches the node from browser
/// traversal. Canvas controls also keep their own Iced focus and hit-test identities.
#[cfg(target_arch = "wasm32")]
struct AccessibleControl {
    /// DOM button associated with the corresponding Iced control.
    element: web_sys::Element,
    /// Click listener forwarding activation as a keyboard interaction.
    callback: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::Event)>,
    /// Last notice version reflected in this button's accessible description.
    presentation: Option<crate::view_model::notices::Presentation>,
    /// Whether the current reconciliation still includes this control.
    present: bool,
}
#[cfg(target_arch = "wasm32")]
impl AccessibleControl {
    /// Update the accessible button name and caption with clipboard status.
    fn copy_feedback(&self, state: super::CopyState) {
        let label = state.label();
        let _ = self.element.set_attribute("aria-label", label);
        self.element.set_text_content(Some(label));
    }
    /// Create a semantic button outside normal Tab order, returning nothing on DOM setup failure.
    fn new(document: &web_sys::Document, control: super::Control) -> Option<Self> {
        use wasm_bindgen::JsCast;
        let element = document.create_element("button").ok()?;
        let id = control.id();
        let name = control.name();
        element.set_id(&format!("accessible.{id}"));
        element.set_attribute("aria-label", &name).ok()?;
        element.set_attribute("tabindex", "-1").ok()?;
        element.set_attribute("data-iced-control", &id).ok()?;
        element.set_text_content(Some(&name));
        let callback =
            wasm_bindgen::closure::Closure::<dyn FnMut(web_sys::Event)>::new(move |_| {
                ACCESSIBLE_OUTPUT.with(|output| {
                    if let Some(output) = output.borrow().as_ref() {
                        let _ = output.unbounded_send(super::Message::Activate(
                            control,
                            super::Opening::Keyboard,
                        ));
                    }
                });
            });
        element
            .add_event_listener_with_callback("click", callback.as_ref().unchecked_ref())
            .ok()?;
        Some(Self {
            element,
            callback,
            presentation: None,
            present: true,
        })
    }
}
#[cfg(target_arch = "wasm32")]
impl Drop for AccessibleControl {
    /// Unregister the click handler and remove the button from the document.
    fn drop(&mut self) {
        use wasm_bindgen::JsCast;
        let _ = self
            .element
            .remove_event_listener_with_callback("click", self.callback.as_ref().unchecked_ref());
        self.element.remove();
    }
}
/// Mirrors currently exposed Status controls in a browser accessibility section.
#[cfg(target_arch = "wasm32")]
#[derive(Default)]
struct AccessibleTree {
    /// Visually clipped document section containing exposed semantic buttons.
    root: Option<web_sys::Element>,
    /// Last synchronized notice store presentation.
    presentation: Option<crate::view_model::notices::Presentation>,
    /// Foreground surface used to select accessible controls.
    surface: Option<Surface>,
    /// Reusable semantic buttons indexed by their Iced control identities.
    controls: std::collections::HashMap<super::Control, AccessibleControl>,
}
#[cfg(target_arch = "wasm32")]
impl Drop for AccessibleTree {
    /// Detach the accessibility section when its owning tree is released.
    fn drop(&mut self) {
        if let Some(root) = &self.root {
            root.remove();
        }
    }
}
#[cfg(target_arch = "wasm32")]
impl AccessibleTree {
    /// Skip unchanged input and reconcile changed buttons, descriptions, traversal order and
    /// trigger expansion.
    fn sync(
        &mut self,
        component: &super::Component,
        notices: &crate::view_model::notices::NoticeStore,
        surface: Surface,
    ) {
        use super::Control;
        use std::collections::hash_map::Entry;
        // No DOM query, row walk, text preparation or allocation on unchanged input.
        let changed = self.presentation.as_ref() != Some(notices.presentation());
        if !changed && self.surface == Some(surface) {
            return;
        }
        let Some(document) = web_sys::window().and_then(|window| window.document()) else {
            return;
        };
        if self.root.is_none() {
            let Ok(root) = document.create_element("section") else {
                return;
            };
            root.set_id("status.accessibility");
            let _ = root.set_attribute("aria-label", "Status notifications");
            let _ = root.set_attribute("style", "position:absolute;width:1px;height:1px;overflow:hidden;clip-path:inset(50%);white-space:pre-wrap");
            let Some(body) = document.body() else {
                return;
            };
            if body.append_child(&root).is_err() {
                return;
            }
            self.root = Some(root);
        }
        if changed {
            for node in self.controls.values_mut() {
                node.present = false;
            }
            for control in [
                Control::Trigger,
                Control::Close,
                Control::SystemInfo,
                Control::Settings,
            ] {
                if let Entry::Vacant(entry) = self.controls.entry(control) {
                    let Some(node) = AccessibleControl::new(&document, control) else {
                        return;
                    };
                    entry.insert(node);
                }
                self.controls.get_mut(&control).unwrap().present = true;
            }
            for notice in notices.rows() {
                let mut description = None;
                for control in Control::row(notice.id) {
                    if let Entry::Vacant(entry) = self.controls.entry(control) {
                        let Some(node) = AccessibleControl::new(&document, control) else {
                            return;
                        };
                        entry.insert(node);
                    }
                    let node = self.controls.get_mut(&control).unwrap();
                    node.present = true;
                    if node.presentation.as_ref() != Some(notice.presentation()) {
                        if matches!(control, Control::Copy(_)) {
                            node.copy_feedback(notice.copy_state);
                        }
                        let description =
                            description.get_or_insert_with(|| super::description(notice));
                        if node
                            .element
                            .set_attribute("aria-description", description)
                            .is_err()
                        {
                            return;
                        }
                        node.presentation = Some(notice.presentation().clone());
                    }
                }
            }
            self.controls.retain(|_, node| node.present);
        }
        let root = self.root.as_ref().unwrap();
        if self.surface != Some(surface) {
            for (control, node) in &self.controls {
                if !component.contains_control(surface, *control) {
                    node.element.remove();
                }
            }
        }
        // Keep existing nodes in place; insert only changed ordering/new controls.
        let mut cursor = root.first_child();
        for control in component.controls(surface) {
            let element = &self.controls[&control].element;
            if cursor
                .as_ref()
                .is_some_and(|node| node.is_same_node(Some(element)))
            {
                cursor = element.next_sibling();
            } else if root.insert_before(element, cursor.as_ref()).is_err() {
                return;
            }
        }
        let expanded = surface == Surface::Status;
        if self.surface.map(|previous| previous == Surface::Status) != Some(expanded)
            && self.controls[&Control::Trigger]
                .element
                .set_attribute("aria-expanded", if expanded { "true" } else { "false" })
                .is_err()
        {
            return;
        }
        self.presentation = Some(notices.presentation().clone());
        self.surface = Some(surface);
    }
}
/// Synchronize the browser thread's retained semantic tree with Status and its foreground surface.
#[cfg(target_arch = "wasm32")]
pub(crate) fn sync(
    component: &super::Component,
    notices: &crate::view_model::notices::NoticeStore,
    surface: Surface,
) {
    ACCESSIBLE_TREE.with(|tree| tree.borrow_mut().sync(component, notices, surface));
}

/// Refresh copy feedback for an existing browser button without rebuilding the notice list.
pub fn copy_feedback(notices: &super::NoticeStore, id: super::NoticeId) {
    #[cfg(target_arch = "wasm32")]
    ACCESSIBLE_TREE.with(|tree| {
        if let Some(control) = tree.borrow().controls.get(&super::Control::Copy(id))
            && let Some(notice) = notices.get(id)
        {
            control.copy_feedback(notice.copy_state);
        }
    });
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (notices, id);
}
