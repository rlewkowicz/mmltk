use crate::core::layout::{self, Layout};
use crate::core::mouse;
use crate::core::overlay;
use crate::core::renderer;
use crate::core::widget::{Operation, Tree};
use crate::core::{Element, Event, Length, Pixels, Rectangle, Shell, Size, Vector, Widget};

pub struct Grid<'a, Message, Theme = crate::Theme, Renderer = crate::Renderer> {
    spacing: f32,
    columns: Constraint,
    detail_after: Option<usize>,
    width: Option<Pixels>,
    height: Sizing,
    children: Vec<Element<'a, Message, Theme, Renderer>>,
}

enum Constraint {
    MaxWidth(Pixels),
    MinWidth { minimum: Pixels, maximum_columns: usize },
    Amount(usize),
}

impl<'a, Message, Theme, Renderer> Grid<'a, Message, Theme, Renderer>
where
    Renderer: crate::core::Renderer,
{
        pub fn new() -> Self {
        Self::from_vec(Vec::new())
    }

        pub fn with_capacity(capacity: usize) -> Self {
        Self::from_vec(Vec::with_capacity(capacity))
    }

        pub fn with_children(
        children: impl IntoIterator<Item = Element<'a, Message, Theme, Renderer>>,
    ) -> Self {
        let iterator = children.into_iter();

        Self::with_capacity(iterator.size_hint().0).extend(iterator)
    }

        pub fn from_vec(children: Vec<Element<'a, Message, Theme, Renderer>>) -> Self {
        Self {
            spacing: 0.0,
            columns: Constraint::Amount(3),
            detail_after: None,
            width: None,
            height: Sizing::AspectRatio(1.0),
            children,
        }
    }

        pub fn spacing(mut self, amount: impl Into<Pixels>) -> Self {
        self.spacing = amount.into().0;
        self
    }

                        pub fn width(mut self, width: impl Into<Pixels>) -> Self {
        self.width = Some(width.into());
        self
    }

                pub fn height(mut self, height: impl Into<Sizing>) -> Self {
        self.height = height.into();
        self
    }

        pub fn columns(mut self, column: usize) -> Self {
        self.columns = Constraint::Amount(column);
        self
    }

            pub fn fluid(mut self, max_width: impl Into<Pixels>) -> Self {
        self.columns = Constraint::MaxWidth(max_width.into());
        self
    }

    /// Fit as many equal-width columns as the available width permits, up to
    /// the given limit. A narrow viewport always gets at least one column.
    pub fn responsive_columns(mut self, minimum: impl Into<Pixels>, maximum_columns: usize) -> Self {
        self.columns = Constraint::MinWidth {
            minimum: minimum.into(),
            maximum_columns: maximum_columns.max(1),
        };
        self
    }

    /// Lay out a full-width detail after the row containing the chosen cell.
    /// Its tree stays in a dedicated slot as the cell count or width changes.
    pub fn detail_after(
        mut self,
        cell: usize,
        detail: impl Into<Element<'a, Message, Theme, Renderer>>,
    ) -> Self {
        if self.detail_after.is_some() {
            self.children[0] = detail.into();
        } else {
            self.children.insert(0, detail.into());
        }
        self.leading_detail_after(cell)
    }

    /// Use the first child as the detail without moving the existing cells.
    /// Useful when constructing the grid from a vector in widget tree order.
    pub fn leading_detail_after(mut self, cell: usize) -> Self {
        assert!(!self.children.is_empty(), "a detail grid needs a leading child");
        self.detail_after = Some(cell);
        self.height = Sizing::EvenlyDistribute(Length::Shrink);
        self
    }

        pub fn push(mut self, child: impl Into<Element<'a, Message, Theme, Renderer>>) -> Self {
        self.children.push(child.into());
        self
    }

        pub fn push_maybe(
        self,
        child: Option<impl Into<Element<'a, Message, Theme, Renderer>>>,
    ) -> Self {
        if let Some(child) = child {
            self.push(child)
        } else {
            self
        }
    }

        pub fn extend(
        self,
        children: impl IntoIterator<Item = Element<'a, Message, Theme, Renderer>>,
    ) -> Self {
        children.into_iter().fold(self, Self::push)
    }
}

impl<Message, Renderer> Default for Grid<'_, Message, Renderer>
where
    Renderer: crate::core::Renderer,
{
    fn default() -> Self {
        Self::new()
    }
}

impl<'a, Message, Theme, Renderer: crate::core::Renderer>
    FromIterator<Element<'a, Message, Theme, Renderer>> for Grid<'a, Message, Theme, Renderer>
{
    fn from_iter<T: IntoIterator<Item = Element<'a, Message, Theme, Renderer>>>(iter: T) -> Self {
        Self::with_children(iter)
    }
}

impl<Message, Theme, Renderer> Widget<Message, Theme, Renderer>
    for Grid<'_, Message, Theme, Renderer>
where
    Renderer: crate::core::Renderer,
{
    fn diff(&mut self, tree: &mut Tree) {
        tree.diff_children(&mut self.children);
    }

    fn size(&self) -> Size<Length> {
        Size {
            width: self
                .width
                .map(|pixels| Length::Fixed(pixels.0))
                .unwrap_or(Length::Fill),
            height: match self.height {
                Sizing::AspectRatio(_) => Length::Shrink,
                Sizing::EvenlyDistribute(length) => length,
            },
        }
    }

    fn layout(
        &mut self,
        tree: &mut Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let size = self.size();
        let limits = limits.width(size.width).height(size.height);
        let available = limits.max();

        if limits.compression().width && self.width.is_none() {
            return layout::Node::new(Size::ZERO);
        }

        let detail_count = usize::from(self.detail_after.is_some());
        let (details, cells) = self.children.split_at_mut(detail_count);
        let (detail_states, cell_states) = tree.children.split_at_mut(detail_count);
        let cells_per_row = match self.columns {
            Constraint::MaxWidth(pixels) => {
                ((available.width + self.spacing) / (pixels.0 + self.spacing)).ceil() as usize
            }
            Constraint::MinWidth { minimum, maximum_columns } => {
                let fit = ((available.width + self.spacing) / (minimum.0.max(1.0) + self.spacing)) as usize;
                fit.max(1).min(maximum_columns).min(cells.len())
            }
            Constraint::Amount(amount) => amount,
        };

        if cells.is_empty() || cells_per_row == 0 {
            return layout::Node::new(limits.resolve(size.width, size.height, Size::ZERO));
        }

        let cell_width =
            (available.width - self.spacing * (cells_per_row - 1) as f32) / cells_per_row as f32;

        let cell_height = match self.height {
            Sizing::AspectRatio(ratio) => Some(cell_width / ratio),
            Sizing::EvenlyDistribute(Length::Shrink) => None,
            Sizing::EvenlyDistribute(_) => {
                let total_rows = cells.len().div_ceil(cells_per_row);
                Some(
                    (available.height - self.spacing * (total_rows - 1) as f32) / total_rows as f32,
                )
            }
        };

        let cell_limits = layout::Limits::new(
            Size::new(cell_width, cell_height.unwrap_or(0.0)),
            Size::new(cell_width, cell_height.unwrap_or(available.height)),
        );

        let mut nodes = Vec::with_capacity(detail_count + cells.len());
        let detail = details.first_mut().zip(detail_states.first_mut()).map(|(child, state)| {
            child.as_widget_mut().layout(state, renderer, &layout::Limits::new(
                Size::new(available.width, 0.0),
                Size::new(available.width, f32::INFINITY),
            ))
        });
        let detail_height = detail.as_ref().map_or(0.0, |node| node.size().height);
        nodes.extend(detail);
        let detail_row = self.detail_after.map(|index| index.min(cells.len() - 1) / cells_per_row);
        let mut y = 0.0;
        let equalize = cell_height.is_none() && matches!(self.columns, Constraint::MinWidth { .. });
        for (row, (children, states)) in cells.chunks_mut(cells_per_row)
            .zip(cell_states.chunks_mut(cells_per_row)).enumerate()
        {
            let start = nodes.len();
            if row > 0 {
                y += self.spacing;
            }
            let mut x = 0.0;
            let mut height = 0.0_f32;
            let mut uneven = false;
            for (child, state) in children.iter_mut().zip(states.iter_mut()) {
                let node = child.as_widget_mut().layout(state, renderer, &cell_limits).move_to((x, y));
                uneven |= equalize && nodes.len() != start && node.size().height != height;
                height = height.max(node.size().height);
                x += node.size().width + self.spacing;
                nodes.push(node);
            }
            // A wrapped label sets the row height. Only shorter siblings need
            // another layout to make their entire allocated cell interactive.
            if uneven {
                let size = Size::new(cell_width, height);
                let limits = layout::Limits::new(size, size);
                for (node, (child, state)) in nodes[start..].iter_mut().zip(children.iter_mut().zip(states)) {
                    if node.size().height < height {
                        let position = node.bounds().position();
                        *node = child.as_widget_mut().layout(state, renderer, &limits).move_to(position);
                    }
                }
            }
            y += cell_height.unwrap_or(height);
            if detail_row == Some(row) {
                if detail_height > 0.0 {
                    y += self.spacing;
                }
                nodes[0].move_to_mut((0.0, y));
                y += detail_height;
            }
        }

        layout::Node::with_children(Size::new(available.width, y), nodes)
    }

    fn operate(
        &mut self,
        tree: &mut Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn Operation,
    ) {
        operation.container(None, layout.bounds());
        operation.traverse(&mut |operation| {
            let mut children = self.children.iter_mut().zip(&mut tree.children).zip(layout.children());
            let mut detail = self.detail_after.and_then(|_| children.next());
            for ((child, state), cell) in children {
                if detail.as_ref().is_some_and(|(_, body)| body.bounds().y < cell.bounds().y)
                    && let Some(((editor, editor_state), body)) = detail.take() {
                    editor.as_widget_mut().operate(editor_state, body, renderer, operation);
                }
                child.as_widget_mut().operate(state, cell, renderer, operation);
            }
            if let Some(((editor, state), body)) = detail {
                editor.as_widget_mut().operate(state, body, renderer, operation);
            }
        });
    }

    fn update(
        &mut self,
        tree: &mut Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        for ((child, tree), layout) in self
            .children
            .iter_mut()
            .zip(&mut tree.children)
            .zip(layout.children())
        {
            child
                .as_widget_mut()
                .update(tree, event, layout, cursor, renderer, shell, viewport);
        }
    }

    fn mouse_interaction(
        &self,
        tree: &Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &Renderer,
    ) -> mouse::Interaction {
        self.children
            .iter()
            .zip(&tree.children)
            .zip(layout.children())
            .map(|((child, tree), layout)| {
                child
                    .as_widget()
                    .mouse_interaction(tree, layout, cursor, viewport, renderer)
            })
            .max()
            .unwrap_or_default()
    }

    fn draw(
        &self,
        tree: &Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        if let Some(viewport) = layout.bounds().intersection(viewport) {
            for ((child, tree), layout) in self
                .children
                .iter()
                .zip(&tree.children)
                .zip(layout.children())
                .filter(|(_, layout)| layout.bounds().intersects(&viewport))
            {
                child
                    .as_widget()
                    .draw(tree, renderer, theme, style, layout, cursor, &viewport);
            }
        }
    }

    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut Tree,
        layout: Layout<'b>,
        renderer: &Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, Message, Theme, Renderer>> {
        overlay::from_children(
            &mut self.children,
            tree,
            layout,
            renderer,
            viewport,
            translation,
        )
    }
}

impl<'a, Message, Theme, Renderer> From<Grid<'a, Message, Theme, Renderer>>
    for Element<'a, Message, Theme, Renderer>
where
    Message: 'a,
    Theme: 'a,
    Renderer: crate::core::Renderer + 'a,
{
    fn from(row: Grid<'a, Message, Theme, Renderer>) -> Self {
        Self::new(row)
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Sizing {
                        AspectRatio(f32),

            EvenlyDistribute(Length),
}

impl From<f32> for Sizing {
    fn from(height: f32) -> Self {
        Self::EvenlyDistribute(Length::from(height))
    }
}

impl From<Length> for Sizing {
    fn from(height: Length) -> Self {
        Self::EvenlyDistribute(height)
    }
}

pub fn aspect_ratio(width: impl Into<Pixels>, height: impl Into<Pixels>) -> Sizing {
    Sizing::AspectRatio(width.into().0 / height.into().0)
}
