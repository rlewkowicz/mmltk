//! A decoration may constrain or paint one existing element. Preserve the child's
//! own layout node and forward its events, focus operations and overlays in place.
use crate::fluent_theme::{Element, Theme};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Size, Vector};

/// Customize layout, input and painting of one existing widget while retaining its layout node.
pub(crate) trait Decoration: Sized {
    /// Default-constructible state retained in the decoration's own tree entry.
    type State: Default + 'static;

    /// Bind this decoration to a single child with the same message type.
    fn wrap<'a, M: 'a>(self, child: Element<'a, M>) -> Element<'a, M>
    where
        Self: 'a,
    {
        Element::new(Layer {
            decoration: self,
            child,
        })
    }

    /// Reconcile retained decoration state and reset the child tree if its key changed.
    fn diff<M>(&mut self, tree: &mut widget::Tree, child: &mut Element<'_, M>) {
        let state = tree.state.downcast_mut::<Self::State>();
        if self.child_key_changed(state) {
            tree.children.clear();
        }
        self.reconcile(state);
        tree.diff_children(std::slice::from_mut(child));
    }
    /// Update persistent state to match this instance before diffing the child.
    fn reconcile(&self, _state: &mut Self::State) {}
    /// Return true when the previous child state can no longer be reused.
    fn child_key_changed(&self, _state: &mut Self::State) -> bool {
        false
    }
    /// Transform the child's requested size, passing it through by default.
    fn size(&self, child: Size<Length>) -> Size<Length> {
        child
    }
    /// Adjust available layout constraints before measuring the child.
    fn limits(&self, limits: &layout::Limits) -> layout::Limits {
        *limits
    }
    /// Provide an optional operation to inspect the completed layout outside intrinsic measurement.
    fn inspection(&mut self) -> Option<&mut dyn widget::Operation> {
        None
    }
    /// Observe an operation after it visits the child.
    fn operate(&self, _child: &widget::Tree, _operation: &mut dyn widget::Operation) {}
    /// Prepare mutable child state before filtering the incoming event.
    fn before_input(&self, _child: &mut widget::Tree) {}
    /// Return the event to forward or consume it by returning no event.
    fn input<'e, M>(
        &self,
        _state: &mut Self::State,
        _input: Input<'_>,
        event: &'e Event,
        _shell: &mut Shell<'_, M>,
    ) -> Option<&'e Event> {
        Some(event)
    }
    /// Respond after the child handles a redraw, receiving the visible intersection if any.
    fn redraw<M>(
        &self,
        _tree: &mut widget::Tree,
        _now: iced::time::Instant,
        _visible: Option<Rectangle>,
        _shell: &mut Shell<'_, M>,
    ) {
    }
    /// Paint the supplied child frame, optionally adding decoration.
    fn draw<M>(&self, frame: Frame<'_, M>, renderer: &mut iced::Renderer) {
        frame.draw(renderer);
    }
}

/// Iced widget coupling a decoration to exactly one child.
struct Layer<'a, M, D> {
    /// Behavior applied around layout, events and rendering.
    decoration: D,
    /// Wrapped element retaining its original message type.
    child: Element<'a, M>,
}

/// Read-only child and geometry context passed to an input filter.
pub(crate) struct Input<'a> {
    /// Retained tree for the wrapped element.
    pub child: &'a widget::Tree,
    /// Rectangle occupied by the decorated widget.
    pub bounds: Rectangle,
    /// Pointer state supplied with this event.
    pub cursor: mouse::Cursor,
    /// Visible region used for clipping input-related effects.
    pub viewport: &'a Rectangle,
}

/// Borrowed draw context for painting the wrapped widget.
pub(crate) struct Frame<'a, M> {
    /// Decoration tree whose first child holds the wrapped widget state.
    pub tree: &'a widget::Tree,
    /// Active Fluent theme for this render.
    pub theme: &'a Theme,
    /// Inherited renderer styling forwarded to the child.
    pub style: &'a renderer::Style,
    /// Measured child geometry in the current coordinate space.
    pub layout: Layout<'a>,
    /// Pointer location used for hover-dependent painting.
    pub cursor: mouse::Cursor,
    /// Clipping rectangle for this draw.
    pub viewport: &'a Rectangle,
    /// Wrapped widget borrowed for the duration of painting.
    child: &'a (dyn Widget<M, Theme, iced::Renderer> + 'a),
}

impl<M> Frame<'_, M> {
    /// Draw the child with its own state and the supplied renderer.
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
    /// Identify retained state by the decoration's associated state type.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<D::State>()
    }

    /// Allocate default decoration state for a new tree entry.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(D::State::default())
    }

    /// Delegate tree reconciliation to the decoration with mutable child access.
    fn diff(&mut self, tree: &mut widget::Tree) {
        self.decoration.diff(tree, &mut self.child);
    }

    /// Apply the decoration's size policy to the child request.
    fn size(&self) -> Size<Length> {
        self.decoration.size(self.child.as_widget().size())
    }

    /// Preserve the child's void status for layout participation.
    fn is_void(&self) -> bool {
        self.child.as_widget().is_void()
    }

    /// Measure under adjusted limits and run optional inspection outside intrinsic measurement.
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

    /// Forward operations to the child before invoking the decoration hook.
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

    /// Filter events before delivery and notify the decoration after forwarded redraws.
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

    /// Use the wrapped widget's pointer interaction for the current layout.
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

    /// Forward overlay construction with the child's state and the parent translation.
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
    /// Pass a borrowed frame to the decoration's paint hook.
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
