//! A decoration may constrain or paint one existing element. Preserve the child's
//! own layout node and forward its events, focus operations and overlays in place.
use crate::fluent_theme::{Element, Theme};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Size, Vector};

pub(crate) trait Decoration: Sized {
    type State: Default + 'static;

    fn wrap<'a, M: 'a>(self, child: Element<'a, M>) -> Element<'a, M>
    where
        Self: 'a,
    {
        Element::new(Layer {
            decoration: self,
            child,
        })
    }

    fn diff<M>(&mut self, tree: &mut widget::Tree, child: &mut Element<'_, M>) {
        let state = tree.state.downcast_mut::<Self::State>();
        if self.child_key_changed(state) {
            tree.children.clear();
        }
        self.reconcile(state);
        tree.diff_children(std::slice::from_mut(child));
    }
    fn reconcile(&self, _state: &mut Self::State) {}
    fn child_key_changed(&self, _state: &mut Self::State) -> bool {
        false
    }
    fn size(&self, child: Size<Length>) -> Size<Length> {
        child
    }
    fn limits(&self, limits: &layout::Limits) -> layout::Limits {
        *limits
    }
    fn inspection(&mut self) -> Option<&mut dyn widget::Operation> {
        None
    }
    fn operate(&self, _child: &widget::Tree, _operation: &mut dyn widget::Operation) {}
    fn before_input(&self, _child: &mut widget::Tree) {}
    fn input<'e, M>(
        &self,
        _state: &mut Self::State,
        _input: Input<'_>,
        event: &'e Event,
        _shell: &mut Shell<'_, M>,
    ) -> Option<&'e Event> {
        Some(event)
    }
    fn redraw<M>(
        &self,
        _tree: &mut widget::Tree,
        _now: iced::time::Instant,
        _visible: Option<Rectangle>,
        _shell: &mut Shell<'_, M>,
    ) {
    }
    fn draw<M>(&self, frame: Frame<'_, M>, renderer: &mut iced::Renderer) {
        frame.draw(renderer);
    }
}

struct Layer<'a, M, D> {
    decoration: D,
    child: Element<'a, M>,
}

pub(crate) struct Input<'a> {
    pub child: &'a widget::Tree,
    pub bounds: Rectangle,
    pub cursor: mouse::Cursor,
    pub viewport: &'a Rectangle,
}

pub(crate) struct Frame<'a, M> {
    pub tree: &'a widget::Tree,
    pub theme: &'a Theme,
    pub style: &'a renderer::Style,
    pub layout: Layout<'a>,
    pub cursor: mouse::Cursor,
    pub viewport: &'a Rectangle,
    child: &'a (dyn Widget<M, Theme, iced::Renderer> + 'a),
}

impl<M> Frame<'_, M> {
    pub fn draw(&self, renderer: &mut iced::Renderer) {
        self.child.draw(
            &self.tree.children[0],
            renderer,
            self.theme,
            self.style,
            self.layout,
            self.cursor,
            self.viewport,
        );
    }
}

impl<M, D: Decoration> Widget<M, Theme, iced::Renderer> for Layer<'_, M, D> {
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<D::State>()
    }

    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(D::State::default())
    }

    fn diff(&mut self, tree: &mut widget::Tree) {
        self.decoration.diff(tree, &mut self.child);
    }

    fn size(&self) -> Size<Length> {
        self.decoration.size(self.child.as_widget().size())
    }

    fn is_void(&self) -> bool {
        self.child.as_widget().is_void()
    }

    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let child = self.child.as_widget_mut();
        let state = &mut tree.children[0];
        let node = child.layout(state, renderer, &self.decoration.limits(limits));
        if !crate::studio::intrinsic_measurement()
            && let Some(inspection) = self.decoration.inspection()
        {
            child.operate(state, Layout::new(&node), renderer, inspection);
        }
        node
    }

    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.child
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, operation);
        self.decoration.operate(&tree.children[0], operation);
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
        self.decoration.before_input(&mut tree.children[0]);
        let Some(event) = self.decoration.input(
            tree.state.downcast_mut::<D::State>(),
            Input {
                child: &tree.children[0],
                bounds: layout.bounds(),
                cursor,
                viewport,
            },
            event,
            shell,
        ) else {
            return;
        };
        self.child.as_widget_mut().update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
        if let Event::Window(iced::window::Event::RedrawRequested(now)) = event {
            self.decoration
                .redraw(tree, *now, layout.bounds().intersection(viewport), shell);
        }
    }

    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.child.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
    }

    fn overlay<'a>(
        &'a mut self,
        tree: &'a mut widget::Tree,
        layout: Layout<'a>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'a, M, Theme, iced::Renderer>> {
        self.child.as_widget_mut().overlay(
            &mut tree.children[0],
            layout,
            renderer,
            viewport,
            translation,
        )
    }

    // CLEANUP-IGNORE: Iced requires the same draw signature for independent widget and decoration implementations.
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
        self.decoration.draw(
            Frame {
                tree,
                theme,
                style,
                layout,
                cursor,
                viewport,
                child: self.child.as_widget(),
            },
            renderer,
        );
    }
}
