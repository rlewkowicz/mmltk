//! Retained headless widget tests. Each caller owns its renderer and tree.
use iced::advanced::{
    Layout, Shell, layout, mouse,
    renderer::{Headless, Settings},
    widget,
};
use iced::{Event, Point, Rectangle, Size, Vector, window};

#[track_caller]
pub(crate) fn renderer() -> iced::Renderer {
    renderer_with(Settings::default())
}

#[track_caller]
pub(crate) fn renderer_with(settings: Settings) -> iced::Renderer {
    iced::futures::executor::block_on(<iced::Renderer as Headless>::new(settings, Some("wgpu")))
        .expect("widget tests require the container renderer")
}

pub(crate) fn shell<M>(messages: &mut Vec<M>) -> Shell<'_, M> {
    Shell::new(
        &window::Headless,
        iced_runtime::core::shell::Waker::noop(),
        messages,
    )
}

pub(crate) fn limits() -> layout::Limits {
    layout::Limits::new(Size::ZERO, Size::new(200.0, 1000.0))
}

pub(crate) fn pointer_event(pressed: bool, touch: bool, position: Point) -> Event {
    if touch {
        let id = iced::touch::Finger(1);
        Event::Touch(if pressed {
            iced::touch::Event::FingerPressed { id, position }
        } else {
            iced::touch::Event::FingerLifted { id, position }
        })
    } else {
        Event::Mouse(if pressed {
            mouse::Event::ButtonPressed(mouse::Button::Left)
        } else {
            mouse::Event::ButtonReleased(mouse::Button::Left)
        })
    }
}

pub(crate) struct InputHarness<'a> {
    element: crate::fluent_theme::Element<'static, bool>,
    tree: widget::Tree,
    node: layout::Node,
    renderer: &'a iced::Renderer,
}

impl<'a> InputHarness<'a> {
    pub(crate) fn new(
        mut element: crate::fluent_theme::Element<'static, bool>,
        renderer: &'a iced::Renderer,
    ) -> Self {
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        let node = element
            .as_widget_mut()
            .layout(&mut tree, renderer, &limits());
        Self {
            element,
            tree,
            node,
            renderer,
        }
    }

    pub(crate) fn replace(&mut self, element: crate::fluent_theme::Element<'static, bool>) {
        self.element = element;
        self.tree.diff(&mut self.element);
        self.layout();
    }

    pub(crate) fn tree_mut(&mut self) -> &mut widget::Tree {
        &mut self.tree
    }

    pub(crate) fn size(&self) -> Size {
        self.node.size()
    }

    pub(crate) fn layout(&mut self) {
        self.node = self
            .element
            .as_widget_mut()
            .layout(&mut self.tree, self.renderer, &limits());
    }

    pub(crate) fn send(&mut self, event: Event, cursor: mouse::Cursor) -> Vec<bool> {
        self.update(event, cursor).0
    }

    pub(crate) fn update(
        &mut self,
        event: Event,
        cursor: mouse::Cursor,
    ) -> (
        Vec<bool>,
        window::RedrawRequest,
        Option<iced_runtime::core::shell::Diff>,
    ) {
        let mut messages = Vec::new();
        let mut shell = shell(&mut messages);
        shell.dispatch(&event, |event, shell| {
            self.element.as_widget_mut().update(
                &mut self.tree,
                event,
                Layout::new(&self.node),
                cursor,
                self.renderer,
                shell,
                &Rectangle::new(Point::ORIGIN, Size::new(200.0, 1000.0)),
            );
        });
        let redraw = shell.redraw_request();
        let invalid = shell.is_layout_invalid();
        (messages, redraw, invalid)
    }

    pub(crate) fn operate(&mut self, operation: &mut dyn widget::Operation) {
        self.element.as_widget_mut().operate(
            &mut self.tree,
            Layout::new(&self.node),
            self.renderer,
            operation,
        );
    }

    pub(crate) fn has_overlay(&mut self) -> bool {
        self.element
            .as_widget_mut()
            .overlay(
                &mut self.tree,
                Layout::new(&self.node),
                self.renderer,
                &Rectangle::with_size(self.node.size()),
                Vector::ZERO,
            )
            .is_some()
    }
}
