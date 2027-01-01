//! The trigger participates in ordinary flow. Its optional panel belongs
//! to the window overlay, outside enclosing cards and scroll clips.
use crate::fluent_theme::{Element, Theme};
use crate::view::{modal, shared::scroll};
use iced::advanced::widget::{
    Operation,
    operation::{self, Outcome},
};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::keyboard::{self, Key, key::Named};
use iced::{Event, Length, Point, Rectangle, Size, Vector, touch};

/// Pair a trigger with an optional popup panel and its dismissal message.
pub(super) fn view<'a, M: Clone + 'a>(
    trigger: Element<'a, M>,
    panel: Option<Element<'a, M>>,
    dismiss: M,
) -> Element<'a, M> {
    Element::new(Dropdown {
        trigger,
        panel,
        dismiss,
        dismissed: false,
    })
}

/// Trigger widget retaining its popup as a separate overlay subtree.
struct Dropdown<'a, M> {
    /// Always visible control used to open or close the panel.
    trigger: Element<'a, M>,
    /// Popup content mounted only while the selection is open.
    panel: Option<Element<'a, M>>,
    /// Message sent to close the open panel.
    dismiss: M,
    /// Local dismissal guard covering input before the controller receives the close message.
    dismissed: bool,
}

impl<M: Clone> Widget<M, Theme, iced::Renderer> for Dropdown<'_, M> {
    /// Retain the trigger and reconcile a second child only while the popup exists.
    fn diff(&mut self, tree: &mut widget::Tree) {
        if let Some(panel) = &mut self.panel {
            tree.diff_children(&mut [self.trigger.as_widget_mut(), panel.as_widget_mut()]);
        } else {
            tree.diff_children(&mut [self.trigger.as_widget_mut()]);
        }
    }

    /// Use the trigger's requested size so the overlay reserves no page space.
    fn size(&self) -> Size<Length> {
        self.trigger.as_widget().size()
    }

    /// Measure the trigger under the parent constraints.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.trigger
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }

    /// Forward page operations to the trigger in its ordinary layout.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn Operation,
    ) {
        self.trigger
            // CLEANUP-IGNORE: Iced child operation forwarding borders the Widget update signature. Status routes different input.
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, operation);
    }

    // CLEANUP-IGNORE: Widget::update has fixed parameters. Decoration intercepts the events that this trigger receives directly.
    /// Deliver in-page input to the trigger with its retained state.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, M>,
        viewport: &Rectangle,
    ) {
        // CLEANUP-IGNORE: The trigger implements Iced Widget. StatusText updates a Text leaf with a separate state type.
        self.trigger.as_widget_mut().update(
            // CLEANUP-IGNORE: Widget::update arguments precede the required draw signature in both implementations.
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
    }

    // CLEANUP-IGNORE: Iced requires the same draw signature for the trigger and StatusText.
    /// Paint the trigger independently of the popup layer.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        // CLEANUP-IGNORE: This draw call targets the trigger, while the Status host and editor use their own widget trees.
        self.trigger.as_widget().draw(
            // CLEANUP-IGNORE: The draw arguments and mouse signature are fixed by Widget.
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            // CLEANUP-IGNORE: The draw terminator adjoins the Widget mouse signature. DetailText handles its own selection.
            viewport,
        );
    }

    /// Use the trigger's interaction for pointer feedback in the underlying page.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        // CLEANUP-IGNORE: The trigger owns the cursor until its panel opens. The Status host forwards to a different child.
        self.trigger.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            // CLEANUP-IGNORE: The mouse call ends at a required overlay signature. Dataset presentation uses the inner child layout.
            cursor,
            viewport,
            renderer,
        )
    }

    /// Build an anchored panel overlay while the popup is present and undismissed.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, M, Theme, iced::Renderer>> {
        let Some(panel) = self.panel.as_mut().filter(|_| !self.dismissed) else {
            return self.trigger.as_widget_mut().overlay(
                &mut tree.children[0],
                layout,
                renderer,
                viewport,
                translation,
            );
        };
        let (button, content) = tree.children.split_at_mut(1);
        Some(overlay::Element::new(Box::new(Panel {
            content: panel,
            tree: &mut content[0],
            trigger: layout.bounds() + translation,
            button: &mut self.trigger,
            button_tree: &mut button[0],
            button_layout: layout,
            dismiss: &self.dismiss,
            dismissed: &mut self.dismissed,
        })))
    }
}

/// Borrowed overlay connecting the popup and its originating button.
struct Panel<'a, 'b, M> {
    /// Mounted popup content receiving focus and input.
    content: &'a mut Element<'b, M>,
    /// Retained widget tree for the panel contents.
    tree: &'a mut widget::Tree,
    /// Trigger bounds in overlay coordinates for placement and hit testing.
    trigger: Rectangle,
    /// Underlying button used to inspect trigger focus.
    button: &'a mut Element<'b, M>,
    /// Retained state of the opening button.
    button_tree: &'a mut widget::Tree,
    /// Button geometry used when operating on its focus.
    button_layout: Layout<'a>,
    /// Borrowed close message published for outside input or Escape.
    dismiss: &'a M,
    /// Flag shared with the trigger to remove stale hit targets immediately.
    dismissed: &'a mut bool,
}

impl<M> Panel<'_, '_, M> {
    /// Cycle panel focus and reveal the newly focused control inside its scroll pane.
    fn traverse(&mut self, layout: Layout<'_>, renderer: &iced::Renderer, reverse: bool) {
        let widget = self.content.as_widget_mut();
        let mut cycle = modal::cycle_focus(reverse);
        widget.operate(self.tree, layout, renderer, &mut cycle);
        if let Outcome::Chain(mut select) = cycle.finish() {
            widget.operate(self.tree, layout, renderer, select.as_mut());
        }
        if let Some(id) = modal::focused(self.content, self.tree, layout, renderer) {
            let widget = self.content.as_widget_mut();
            let mut find = scroll::FindControl::new(id);
            widget.operate(
                self.tree,
                layout,
                renderer,
                &mut operation::black_box(&mut find),
            );
            if let Outcome::Some(Some(bounds)) = find.finish()
                && let Some(pane) = bounds.ancestors.last()
                && let Some(id) = &pane.id
            {
                let y = scroll::reveal_axis(
                    bounds.target.y,
                    bounds.target.height,
                    pane.bounds.y,
                    pane.bounds.height,
                );
                let offset = iced::widget::operation::AbsoluteOffset { x: 0.0, y };
                widget.operate(
                    self.tree,
                    layout,
                    renderer,
                    &mut operation::scrollable::scroll_by(id.clone(), offset),
                );
            }
        }
    }
}

impl<M: Clone> overlay::Overlay<M, Theme, iced::Renderer> for Panel<'_, '_, M> {
    /// Fit the popup to the trigger width and available viewport, preferring placement below.
    fn layout(&mut self, renderer: &iced::Renderer, bounds: Size) -> layout::Node {
        let width = self.trigger.width.min(bounds.width);
        let x = self.trigger.x.clamp(0.0, bounds.width - width);
        let below = self.trigger.y + self.trigger.height + 4.0;
        let above = self.trigger.y - 4.0;
        let space = bounds.height - below;
        let height = space.max(above).clamp(0.0, bounds.height);
        let panel = self.content.as_widget_mut().layout(
            self.tree,
            renderer,
            &layout::Limits::new(Size::new(width, 0.0), Size::new(width, height)),
        );
        let y = if panel.size().height <= space {
            below
        } else {
            above - panel.size().height
        };
        let bottom = (bounds.height - panel.size().height).max(0.0);
        panel.move_to(Point::new(x, y.clamp(0.0, bottom)))
    }

    // CLEANUP-IGNORE: Iced overlay draw uses panel bounds here and the full viewport for the Status overlay.
    /// Render the popup contents with the overlay's measured bounds.
    fn draw(
        &self,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
    ) {
        self.content.as_widget().draw(
            self.tree,
            renderer,
            theme,
            style,
            layout,
            cursor,
            &layout.bounds(),
        );
    }

    /// Route widget operations through the mounted popup content.
    fn operate(
        &mut self,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn Operation,
    ) {
        // CLEANUP-IGNORE: Overlay operation dispatch precedes the fixed update signature. Dismissal and gap handling differ.
        self.content
            .as_widget_mut()
            .operate(self.tree, layout, renderer, operation);
    }

    /// Handle outside dismissal and keyboard traversal before forwarding ordinary panel input.
    fn update(
        &mut self,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, M>,
    ) {
        let bounds = layout.bounds();
        let press = match event {
            Event::Mouse(mouse::Event::ButtonPressed(_)) => cursor.position(),
            Event::Touch(touch::Event::FingerPressed { position, .. }) => Some(*position),
            _ => None,
        };
        let dismiss = match event {
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: Key::Named(Named::Escape),
                ..
            }) => true,
            Event::Mouse(mouse::Event::WheelScrolled { .. }) => !cursor.is_over(bounds),
            _ => press.is_some_and(|p| !bounds.contains(p)),
        };
        if dismiss {
            *self.dismissed = true;
            shell.publish(self.dismiss.clone());
            // Remove the old hit target before the next event in the batch.
            shell.invalidate_layout_with(iced_runtime::core::shell::Diff::Overlay);
            if press.is_none_or(|p| self.trigger.contains(p)) {
                shell.capture_event();
            }
            return;
        }
        let traversal = match event {
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: Key::Named(key @ (Named::Tab | Named::ArrowUp | Named::ArrowDown)),
                modifiers,
                ..
            }) => Some(*key == Named::ArrowUp || (*key == Named::Tab && modifiers.shift())),
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: Key::Named(Named::Enter | Named::Space),
                ..
            }) if modal::focused(self.button, self.button_tree, self.button_layout, renderer)
                .is_some() =>
            {
                return;
            }
            _ => None,
        };
        // A newly opened menu keeps its trigger focused until entry.
        if press.is_some() || traversal.is_some() {
            self.button.as_widget_mut().operate(
                self.button_tree,
                self.button_layout,
                renderer,
                &mut operation::focusable::unfocus(),
            );
        }
        if let Some(reverse) = traversal {
            self.traverse(layout, renderer, reverse);
            shell.request_redraw();
            shell.capture_event();
            return;
        }
        self.content
            .as_widget_mut()
            .update(self.tree, event, layout, cursor, renderer, shell, &bounds);
        if matches!(event, Event::Keyboard(_) | Event::Touch(_))
            || (matches!(event, Event::Mouse(_)) && cursor.is_over(bounds))
        {
            shell.capture_event();
        }
    }

    /// Resolve pointer interaction from the popup content.
    fn mouse_interaction(
        &self,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        let interaction = self.content.as_widget().mouse_interaction(
            self.tree,
            layout,
            cursor,
            &layout.bounds(),
            renderer,
        );
        if cursor.is_over(layout.bounds()) {
            interaction.max(mouse::Interaction::Idle)
        } else {
            interaction
        }
    }

    /// Forward nested overlays produced by controls inside the panel.
    fn overlay<'a>(
        &'a mut self,
        layout: Layout<'a>,
        renderer: &iced::Renderer,
    ) -> Option<overlay::Element<'a, M, Theme, iced::Renderer>> {
        self.content.as_widget_mut().overlay(
            self.tree,
            layout,
            renderer,
            &layout.bounds(),
            Vector::ZERO,
        )
    }
}
