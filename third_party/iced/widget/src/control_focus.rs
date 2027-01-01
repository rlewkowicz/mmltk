use crate::core::{Border, Color, Event, Rectangle, Shell, border, keyboard, mouse, renderer, touch, window};
use crate::core::widget::{Activation, Id, operation::Focusable};

/// Retained keyboard focus for controls with their own pointer gesture handling.
#[derive(Debug, Default)]
pub(crate) struct ControlFocus {
    id: Option<Id>,
    focused: bool,
    visible: bool,
}

impl Focusable for ControlFocus {
    fn is_focused(&self) -> bool { self.focused }
    fn is_focus_visible(&self) -> bool { self.visible }
    fn focus(&mut self) {
        self.focused = true;
        self.visible = true;
    }
    fn unfocus(&mut self) {
        self.focused = false;
        self.visible = false;
    }
}

impl ControlFocus {
    pub(crate) fn pointer(&mut self, focused: bool) {
        self.focused = focused;
        self.visible = false;
    }

    /// Tell the owner when a different control took this tree slot.
    pub(crate) fn reconcile(&mut self, id: &Option<Id>, enabled: bool) -> bool {
        let changed = &self.id != id;
        if changed {
            self.id.clone_from(id);
        }
        if changed || !enabled {
            self.unfocus();
        }
        changed
    }

    pub(crate) fn update<M>(
        &mut self,
        event: &Event,
        over: bool,
        action: Option<impl FnOnce() -> M>,
        shell: &mut Shell<'_, M>,
    ) -> bool {
        match event {
            Event::Activation(Activation::Direct { focus }) if !shell.is_event_captured() => {
                if let Some(action) = action {
                    if *focus {
                        self.pointer(true);
                    }
                    shell.publish(action());
                    shell.request_redraw();
                    shell.capture_event();
                    return true;
                }
            }
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: keyboard::Key::Named(keyboard::key::Named::Enter | keyboard::key::Named::Space),
                modifiers, repeat, ..
            }) if self.focused && modifiers.is_empty() && !shell.is_event_captured() => {
                if let Some(action) = action {
                    if !repeat {
                        shell.publish(action());
                    }
                    self.visible = true;
                    shell.request_redraw();
                    shell.capture_event();
                    return true;
                }
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                self.pointer(action.is_some() && over);
            }
            Event::Window(window::Event::Unfocused) => self.unfocus(),
            _ => {}
        }
        false
    }

    pub(crate) fn draw(&self, renderer: &mut impl renderer::Renderer, bounds: Rectangle, color: Color, radius: border::Radius) {
        if self.visible {
            renderer.fill_quad(renderer::Quad {
                bounds,
                border: Border { color, width: 2.0, radius },
                ..renderer::Quad::default()
            }, Color::TRANSPARENT);
        }
    }
}
