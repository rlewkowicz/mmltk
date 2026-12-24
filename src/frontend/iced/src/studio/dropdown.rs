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

pub(super) fn view<'a, M: Clone + 'a>(
    trigger: Element<'a, M>,
    panel: Option<Element<'a, M>>,
    dismiss: M,
) -> Element<'a, M> {
    Element::new(Dropdown {
        trigger,
        panel,
        dismiss,
    })
}

struct Dropdown<'a, M> {
    trigger: Element<'a, M>,
    panel: Option<Element<'a, M>>,
    dismiss: M,
}

impl<M: Clone> Widget<M, Theme, iced::Renderer> for Dropdown<'_, M> {
    fn diff(&mut self, tree: &mut widget::Tree) {
        if let Some(panel) = &mut self.panel {
            tree.diff_children(&mut [self.trigger.as_widget_mut(), panel.as_widget_mut()]);
        } else {
            tree.diff_children(&mut [self.trigger.as_widget_mut()]);
        }
    }

    fn size(&self) -> Size<Length> {
        self.trigger.as_widget().size()
    }

    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let trigger = self.trigger.as_widget_mut();
        let node = trigger.layout(&mut tree.children[0], renderer, limits);
        if self.panel.is_some() {
            // Only the panel owns keyboard input until dismissal restores the trigger.
            trigger.operate(
                &mut tree.children[0],
                Layout::new(&node),
                renderer,
                &mut operation::focusable::unfocus(),
            );
        }
        node
    }

    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn Operation,
    ) {
        self.trigger
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, operation);
    }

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
        self.trigger.as_widget_mut().update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
    }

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
        self.trigger.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
    }

    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.trigger.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
    }

    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, M, Theme, iced::Renderer>> {
        let Some(panel) = &mut self.panel else {
            return self.trigger.as_widget_mut().overlay(
                &mut tree.children[0],
                layout,
                renderer,
                viewport,
                translation,
            );
        };
        Some(overlay::Element::new(Box::new(Panel {
            content: panel,
            tree: &mut tree.children[1],
            trigger: layout.bounds() + translation,
            dismiss: &self.dismiss,
        })))
    }
}

struct Panel<'a, 'b, M> {
    content: &'a mut Element<'b, M>,
    tree: &'a mut widget::Tree,
    trigger: Rectangle,
    dismiss: &'a M,
}

impl<M> Panel<'_, '_, M> {
    fn traverse(&mut self, layout: Layout<'_>, renderer: &iced::Renderer, reverse: bool) {
        let widget = self.content.as_widget_mut();
        let mut cycle = modal::cycle_focus(reverse);
        widget.operate(self.tree, layout, renderer, &mut cycle);
        if let Outcome::Chain(mut select) = cycle.finish() {
            widget.operate(self.tree, layout, renderer, select.as_mut());
        }
        let mut focused = operation::focusable::find_focused();
        widget.operate(
            self.tree,
            layout,
            renderer,
            &mut operation::black_box(&mut focused),
        );
        if let Outcome::Some(id) = focused.finish() {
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

    fn operate(
        &mut self,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn Operation,
    ) {
        self.content
            .as_widget_mut()
            .operate(self.tree, layout, renderer, operation);
    }

    fn update(
        &mut self,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, M>,
    ) {
        let bounds = layout.bounds();
        let outside = match event {
            Event::Mouse(mouse::Event::ButtonPressed(_) | mouse::Event::WheelScrolled { .. }) => {
                !cursor.is_over(bounds)
            }
            Event::Touch(touch::Event::FingerPressed { position, .. }) => {
                !bounds.contains(*position)
            }
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: Key::Named(Named::Escape),
                ..
            }) => true,
            _ => false,
        };
        if outside {
            shell.publish(self.dismiss.clone());
            shell.capture_event();
            return;
        }
        if let Event::Keyboard(keyboard::Event::KeyPressed {
            key: Key::Named(key @ (Named::Tab | Named::ArrowUp | Named::ArrowDown)),
            modifiers,
            ..
        }) = event
        {
            self.traverse(
                layout,
                renderer,
                *key == Named::ArrowUp || (*key == Named::Tab && modifiers.shift()),
            );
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
