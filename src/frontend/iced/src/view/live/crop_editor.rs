use super::Message;
use crate::fluent_theme::{Element, Theme};
use crate::generated::{LiveCaptureFacts, LiveCrop, LiveGeometryIdentity, VisualRegion};
use crate::presentation_surface::{
    self, Surface,
    geometry::{HANDLES, Handle, MOVE},
};
use iced::advanced::{Layout, Renderer as _, Shell, Widget, layout, mouse, renderer, widget};
use iced::widget::{button, column, container, text, text_input};
use iced::{Border, Color, Event, Fill, Length, Rectangle, Size};

const HANDLE_IDS: [&str; 8] = [
    "live.crop.handle.nw",
    "live.crop.handle.n",
    "live.crop.handle.ne",
    "live.crop.handle.e",
    "live.crop.handle.se",
    "live.crop.handle.s",
    "live.crop.handle.sw",
    "live.crop.handle.w",
];
pub(crate) const PREVIEW_ID: &str = "live.crop.preview";

#[derive(Debug, Clone)]
pub enum Edit {
    Width(String),
    Height(String),
    X(String),
    Y(String),
    Select(usize),
    Add,
    Remove,
    Drag(VisualRegion),
    Center,
    Reset,
    Apply,
}

pub(super) struct Editor {
    crop: LiveCrop,
    width: String,
    height: String,
    x: String,
    y: String,
    selected: usize,
}

impl Editor {
    pub(super) fn sync(editor: &mut Option<Self>, capture: Option<&LiveCaptureFacts>) {
        let Some(capture) = capture.filter(|facts| admitted(&facts.committed, facts)) else {
            *editor = None;
            return;
        };
        if editor
            .as_ref()
            .is_some_and(|editor| editor.crop.identity == capture.identity)
        {
            return;
        }
        let region = capture
            .regions
            .first()
            .unwrap_or(&capture.committed)
            .clone();
        *editor = Some(Self {
            width: region.width.to_string(),
            height: region.height.to_string(),
            x: offset(region.x, region.width, capture.sourceextent.width).to_string(),
            y: offset(region.y, region.height, capture.sourceextent.height).to_string(),
            selected: 0,
            crop: LiveCrop {
                identity: capture.identity.clone(),
                region,
                regions: capture.regions.clone(),
            },
        });
    }

    fn replace(&mut self, region: VisualRegion) {
        if self.crop.region.width != region.width || self.width.parse() != Ok(region.width) {
            self.width = region.width.to_string();
        }
        if self.crop.region.height != region.height || self.height.parse() != Ok(region.height) {
            self.height = region.height.to_string();
        }
        self.crop.region = region;
    }

    fn valid(&self, capture: &LiveCaptureFacts) -> bool {
        let region = &self.crop.region;
        self.crop.identity == capture.identity
            && self.width.parse() == Ok(region.width)
            && self.height.parse() == Ok(region.height)
            && admitted(region, capture)
            && self.x.parse() == Ok(offset(region.x, region.width, capture.sourceextent.width))
            && self.y.parse() == Ok(offset(region.y, region.height, capture.sourceextent.height))
            && self.crop.regions.iter().all(|r| admitted(r, capture))
    }

    pub(super) fn edit(
        &mut self,
        identity: &LiveGeometryIdentity,
        edit: Edit,
        capture: &LiveCaptureFacts,
    ) -> Option<LiveCrop> {
        if &self.crop.identity != identity || identity != &capture.identity {
            return None;
        }
        let region = &mut self.crop.region;
        match edit {
            Edit::Select(index) if index < self.crop.regions.len() => {
                self.selected = index;
                self.replace(self.crop.regions[index].clone());
            }
            Edit::Add if self.crop.regions.len() < capture.maximumregions as usize => {
                if self.crop.regions.is_empty() {
                    self.crop.regions.push(self.crop.region.clone());
                }
                let added = self.crop.region.clone();
                self.selected = self.crop.regions.len();
                self.crop.regions.push(added);
            }
            Edit::Remove if self.crop.regions.len() > 1 => {
                self.crop.regions.remove(self.selected);
                self.selected = self.selected.min(self.crop.regions.len() - 1);
                self.replace(self.crop.regions[self.selected].clone());
            }
            Edit::X(value) => {
                self.x = value;
                if let Some(x) = position(&self.x, region.width, capture.sourceextent.width) {
                    region.x = x;
                }
                if let Some(selected) = self.crop.regions.get_mut(self.selected) {
                    *selected = self.crop.region.clone();
                }
                return None;
            }
            Edit::Y(value) => {
                self.y = value;
                if let Some(y) = position(&self.y, region.height, capture.sourceextent.height) {
                    region.y = y;
                }
                if let Some(selected) = self.crop.regions.get_mut(self.selected) {
                    *selected = self.crop.region.clone();
                }
                return None;
            }
            Edit::Width(value) => {
                self.width = value;
                if let Some(width) = dimension(
                    &self.width,
                    capture.maximumcrop.width,
                    capture.sourceextent.width,
                ) {
                    region.width = width;
                    region.x = region.x.min(capture.sourceextent.width - width);
                }
            }
            Edit::Height(value) => {
                self.height = value;
                if let Some(height) = dimension(
                    &self.height,
                    capture.maximumcrop.height,
                    capture.sourceextent.height,
                ) {
                    region.height = height;
                    region.y = region.y.min(capture.sourceextent.height - height);
                }
            }
            Edit::Drag(region) if admitted(&region, capture) => self.replace(region),
            Edit::Center => {
                region.x = (capture.sourceextent.width - region.width) / 2;
                region.y = (capture.sourceextent.height - region.height) / 2;
                let centered = region.clone();
                self.replace(centered);
            }
            Edit::Reset => {
                self.crop.regions = capture.defaultregions.clone();
                self.selected = 0;
                self.replace(
                    self.crop
                        .regions
                        .first()
                        .unwrap_or(&capture.defaultcrop)
                        .clone(),
                );
            }
            Edit::Apply if self.valid(capture) => return Some(self.crop.clone()),
            _ => {}
        }
        if let Some(selected) = self.crop.regions.get_mut(self.selected) {
            *selected = self.crop.region.clone();
        }
        let r = &self.crop.region;
        self.x = offset(r.x, r.width, capture.sourceextent.width).to_string();
        self.y = offset(r.y, r.height, capture.sourceextent.height).to_string();
        None
    }

    pub(super) fn controls<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        enabled: bool,
    ) -> Element<'a, Message> {
        let message = move |edit| Message::Crop(capture.identity.clone(), edit);
        let mut choices = crate::view::shared::controls::grid(105.0, 6);
        for index in 0..self.crop.regions.len().max(1) {
            choices = choices.push(
                button(text(format!("Crop {}", index + 1)))
                    .focusable()
                    .width(iced::Fill)
                    .style(if index == self.selected {
                        crate::fluent_theme::button_primary
                    } else {
                        crate::fluent_theme::button_secondary
                    })
                    .on_press_maybe(enabled.then(|| message(Edit::Select(index)))),
            );
        }
        choices = choices.push(
            container(
                button("Add crop")
                    .focusable()
                    .width(iced::Fill)
                    .on_press_maybe(
                        (enabled && self.crop.regions.len() < capture.maximumregions as usize)
                            .then(|| message(Edit::Add)),
                    ),
            )
            .id("live.crop.add"),
        );
        choices = choices.push(
            container(
                button("Remove crop")
                    .focusable()
                    .width(iced::Fill)
                    .on_press_maybe(
                        (enabled && self.crop.regions.len() > 1).then(|| message(Edit::Remove)),
                    ),
            )
            .id("live.crop.remove"),
        );
        let dimensions = crate::view::shared::controls::grid(100.0, 4).extend([
            column![
                text("Width (px)"),
                text_input("Width", &self.width)
                    .id("live.crop.width")
                    .on_input_maybe(enabled.then_some(move |value| message(Edit::Width(value))))
                    .width(iced::Fill)
            ]
            .into(),
            column![
                text("Offset X (px)"),
                text_input("0", &self.x)
                    .id("live.crop.x")
                    .on_input_maybe(enabled.then_some(move |v| message(Edit::X(v))))
                    .width(iced::Fill)
            ]
            .into(),
            column![
                text("Offset Y (px)"),
                text_input("0", &self.y)
                    .id("live.crop.y")
                    .on_input_maybe(enabled.then_some(move |v| message(Edit::Y(v))))
                    .width(iced::Fill)
            ]
            .into(),
            column![
                text("Height (px)"),
                text_input("Height", &self.height)
                    .id("live.crop.height")
                    .on_input_maybe(enabled.then_some(move |value| message(Edit::Height(value))))
                    .width(iced::Fill)
            ]
            .into(),
        ]);
        let actions = crate::view::shared::controls::grid(134.0, 3)
            .push(
                crate::view::shared::controls::action_cell(
                    "Center",
                    enabled.then(|| message(Edit::Center)),
                )
                .id("live.crop.center"),
            )
            .push(
                crate::view::shared::controls::action_cell(
                    "Reset to saved layout",
                    enabled.then(|| message(Edit::Reset)),
                )
                .id("live.crop.reset"),
            )
            .push(
                crate::view::shared::controls::action_cell(
                    "Apply and save",
                    (enabled && self.valid(capture)).then(|| message(Edit::Apply)),
                )
                .style(crate::fluent_theme::button_primary)
                .id("live.crop.apply"),
            );
        column![choices, dimensions, actions].spacing(6).into()
    }

    pub(super) fn overlay<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        surface: Surface,
        enabled: bool,
    ) -> Element<'a, Message> {
        Element::new(Overlay {
            region: &self.crop.region,
            regions: &self.crop.regions,
            selected: self.selected,
            capture,
            surface,
            enabled,
        })
    }
}
fn offset(position: u32, size: u32, source: u32) -> i64 {
    position as i64 - ((source - size) / 2) as i64
}
fn position(text: &str, size: u32, source: u32) -> Option<u32> {
    let position = text
        .parse::<i64>()
        .ok()?
        .checked_add(((source - size) / 2) as i64)?;
    (0..=(source - size) as i64)
        .contains(&position)
        .then_some(position as u32)
}

fn admitted(region: &VisualRegion, capture: &LiveCaptureFacts) -> bool {
    region.width <= capture.maximumcrop.width
        && region.height <= capture.maximumcrop.height
        && presentation_surface::metadata::valid_region(region, &capture.sourceextent)
}

fn dimension(text: &str, maximum: u32, extent: u32) -> Option<u32> {
    text.parse()
        .ok()
        .filter(|value| (1..=maximum.min(extent)).contains(value))
}

pub(super) struct Drag {
    identity: LiveGeometryIdentity,
    handle: Handle,
    origin: (f32, f32),
    region: VisualRegion,
}

impl Drag {
    pub(super) fn new(
        identity: LiveGeometryIdentity,
        handle: Handle,
        origin: (f32, f32),
        region: VisualRegion,
    ) -> Self {
        Self {
            identity,
            handle,
            origin,
            region,
        }
    }
    fn region_at(&self, point: (f32, f32), facts: &LiveCaptureFacts) -> VisualRegion {
        self.bounded_region(point, &facts.sourceextent, &facts.maximumcrop)
    }
    pub(super) fn bounded_region(
        &self,
        point: (f32, f32),
        extent: &crate::generated::VisualExtent,
        maximum: &crate::generated::VisualExtent,
    ) -> VisualRegion {
        let delta = (
            (point.0 - self.origin.0).round() as i64,
            (point.1 - self.origin.1).round() as i64,
        );
        self.handle
            .bounded_region(&self.region, extent, maximum, delta)
    }
}

struct Overlay<'a> {
    region: &'a VisualRegion,
    regions: &'a [VisualRegion],
    selected: usize,
    capture: &'a LiveCaptureFacts,
    surface: Surface,
    enabled: bool,
}

impl Overlay<'_> {
    fn rectangles(&self, bounds: Rectangle) -> Option<(Rectangle, Rectangle)> {
        let image = self.surface.fitted_bounds(bounds)?;
        let scale_x = image.width / self.capture.sourceextent.width as f32;
        let scale_y = image.height / self.capture.sourceextent.height as f32;
        Some((
            image,
            Rectangle {
                x: image.x + self.region.x as f32 * scale_x,
                y: image.y + self.region.y as f32 * scale_y,
                width: self.region.width as f32 * scale_x,
                height: self.region.height as f32 * scale_y,
            },
        ))
    }
    fn input(
        &self,
        drag: &mut Option<Drag>,
        event: &Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
        viewport: Rectangle,
        shell: &mut Shell<'_, Message>,
    ) {
        if !self.enabled
            || drag
                .as_ref()
                .is_some_and(|drag| drag.identity != self.capture.identity)
        {
            *drag = None;
        }
        match event {
            Event::Window(iced::window::Event::Unfocused)
            | Event::Touch(iced::touch::Event::FingerLost { .. })
            | Event::Mouse(mouse::Event::CursorLeft) => {
                *drag = None;
                return;
            }
            Event::Mouse(_) => {}
            _ => return,
        }
        let Some((image, crop)) = self.rectangles(bounds) else {
            return;
        };
        let extent = (
            self.capture.sourceextent.width,
            self.capture.sourceextent.height,
        );
        let over = cursor.is_over(bounds) && cursor.is_over(viewport);
        match event {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
                if self.enabled && over =>
            {
                if let Some(point) = cursor.position()
                    && let Some(handle) = Handle::hit(crop, point)
                {
                    *drag = Some(Drag {
                        identity: self.capture.identity.clone(),
                        handle,
                        origin: presentation_surface::source_boundary(image, point, extent),
                        region: self.region.clone(),
                    });
                } else if let Some(point) = cursor.position() {
                    let (x, y) = presentation_surface::source_boundary(image, point, extent);
                    if let Some(index) = self.regions.iter().position(|r| {
                        x >= r.x as f32
                            && y >= r.y as f32
                            && x < (r.x + r.width) as f32
                            && y < (r.y + r.height) as f32
                    }) {
                        shell.publish(Message::Crop(
                            self.capture.identity.clone(),
                            Edit::Select(index),
                        ));
                    }
                }
                shell.capture_event();
            }
            Event::Mouse(
                mouse::Event::CursorMoved { .. }
                | mouse::Event::ButtonReleased(mouse::Button::Left),
            ) if drag.is_some() => {
                let active = drag.as_ref().expect("active crop drag");
                if let Some(point) = cursor.position() {
                    let region = active.region_at(
                        presentation_surface::source_boundary(image, point, extent),
                        self.capture,
                    );
                    if region != *self.region {
                        shell.publish(Message::Crop(active.identity.clone(), Edit::Drag(region)));
                    }
                }
                if matches!(event, Event::Mouse(mouse::Event::ButtonReleased(_))) {
                    *drag = None;
                }
                shell.capture_event();
            }
            Event::Mouse(
                mouse::Event::WheelScrolled { .. }
                | mouse::Event::ButtonPressed(_)
                | mouse::Event::ButtonReleased(_),
            ) if over => shell.capture_event(),
            _ => {}
        }
    }
}

impl Widget<Message, Theme, iced::Renderer> for Overlay<'_> {
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<Option<Drag>>()
    }
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(None::<Drag>)
    }
    fn size(&self) -> Size<Length> {
        Size::new(Fill, Fill)
    }
    fn layout(
        &mut self,
        _: &mut widget::Tree,
        _: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        layout::atomic(limits, Fill, Fill)
    }

    fn operate(
        &mut self,
        _: &mut widget::Tree,
        layout: Layout<'_>,
        _: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        if let Some((image, crop)) = self.rectangles(layout.bounds()) {
            operation.container(Some(&widget::Id::from("live.crop.image")), image);
            operation.container(Some(&widget::Id::from("live.crop.rectangle")), crop);
            for (handle, id) in HANDLES.into_iter().zip(HANDLE_IDS) {
                operation.container(Some(&widget::Id::from(id)), handle.bounds(crop));
            }
        }
    }

    // CLEANUP-OFF: Iced Widget requires this exact update signature for each independent widget.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _: &iced::Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        // CLEANUP-ON
        self.input(
            tree.state.downcast_mut::<Option<Drag>>(),
            event,
            layout.bounds(),
            cursor,
            *viewport,
            shell,
        );
    }

    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        _: &iced::Renderer,
    ) -> mouse::Interaction {
        if !self.enabled {
            return mouse::Interaction::default();
        }
        if let Some(drag) = tree.state.downcast_ref::<Option<Drag>>()
            && drag.identity == self.capture.identity
        {
            return if drag.handle == MOVE {
                mouse::Interaction::Grabbing
            } else {
                drag.handle.interaction()
            };
        }
        if !cursor.is_over(*viewport) {
            return mouse::Interaction::default();
        }
        self.rectangles(layout.bounds())
            .and_then(|(_, crop)| Handle::hit(crop, cursor.position()?))
            .map_or_else(mouse::Interaction::default, Handle::interaction)
    }

    fn draw(
        &self,
        _: &widget::Tree,
        renderer: &mut iced::Renderer,
        _: &Theme,
        _: &renderer::Style,
        layout: Layout<'_>,
        _: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        let Some((image, crop)) = self.rectangles(layout.bounds()) else {
            return;
        };
        let Some(clip) = viewport.intersection(&layout.bounds()) else {
            return;
        };
        renderer.with_layer(clip, |renderer| {
            let end_x = crop.x + crop.width;
            let end_y = crop.y + crop.height;
            for bounds in [
                Rectangle {
                    height: crop.y - image.y,
                    ..image
                },
                Rectangle {
                    y: end_y,
                    height: image.y + image.height - end_y,
                    ..image
                },
                Rectangle {
                    x: image.x,
                    y: crop.y,
                    width: crop.x - image.x,
                    height: crop.height,
                },
                Rectangle {
                    x: end_x,
                    y: crop.y,
                    width: image.x + image.width - end_x,
                    height: crop.height,
                },
            ] {
                if self.regions.len() <= 1 && bounds.width > 0.0 && bounds.height > 0.0 {
                    renderer.fill_quad(
                        renderer::Quad {
                            bounds,
                            ..Default::default()
                        },
                        Color::from_rgba(0.0, 0.0, 0.0, 0.56),
                    );
                }
            }
            for (index, region) in self.regions.iter().enumerate() {
                if index == self.selected {
                    continue;
                }
                let bounds = Rectangle {
                    x: image.x
                        + region.x as f32 * image.width / self.capture.sourceextent.width as f32,
                    y: image.y
                        + region.y as f32 * image.height / self.capture.sourceextent.height as f32,
                    width: region.width as f32 * image.width
                        / self.capture.sourceextent.width as f32,
                    height: region.height as f32 * image.height
                        / self.capture.sourceextent.height as f32,
                };
                renderer.fill_quad(
                    renderer::Quad {
                        bounds,
                        border: Border {
                            width: 2.0,
                            color: Color::from_rgb(0.3, 0.75, 1.0),
                            ..Default::default()
                        },
                        ..Default::default()
                    },
                    Color::from_rgba(0.3, 0.75, 1.0, 0.08),
                );
            }
            renderer.fill_quad(
                renderer::Quad {
                    bounds: crop,
                    border: Border {
                        width: 2.0,
                        color: Color::WHITE,
                        ..Default::default()
                    },
                    ..Default::default()
                },
                Color::TRANSPARENT,
            );
            for handle in HANDLES {
                let bounds = handle.bounds(crop);
                renderer.fill_quad(
                    renderer::Quad {
                        bounds,
                        border: Border {
                            width: 1.0,
                            color: Color::BLACK,
                            ..Default::default()
                        },
                        ..Default::default()
                    },
                    Color::WHITE,
                );
            }
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::{physical_frame, physical_surface, screen_editing};
    use iced::Point;

    #[test]
    fn multiple_crops_edit_independently_with_exact_saved_offsets() {
        let mut capture = screen_editing().capture;
        capture.sourceextent = crate::generated::VisualExtent {
            width: 1920,
            height: 1080,
        };
        capture.maximumcrop = capture.sourceextent.clone();
        capture.maximumregions = 16;
        capture.regions = vec![
            VisualRegion {
                x: 744,
                y: 274,
                width: 432,
                height: 432,
            },
            VisualRegion {
                x: 344,
                y: 324,
                width: 432,
                height: 432,
            },
            VisualRegion {
                x: 1144,
                y: 324,
                width: 432,
                height: 432,
            },
        ];
        capture.defaultregions = capture.regions.clone();
        capture.committed = VisualRegion {
            x: 344,
            y: 274,
            width: 1232,
            height: 482,
        };
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!((&editor.x[..], &editor.y[..]), ("0", "-50"));
        editor.edit(&capture.identity, Edit::Select(1), &capture);
        editor.edit(&capture.identity, Edit::X("-410".into()), &capture);
        let applied = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(applied.regions[1].x, 334);
        assert_eq!(applied.regions[0], capture.regions[0]);
        editor.edit(&capture.identity, Edit::Add, &capture);
        assert_eq!(editor.crop.regions.len(), 4);
        editor.edit(&capture.identity, Edit::Remove, &capture);
        assert_eq!(editor.crop.regions.len(), 3);
        editor.edit(&capture.identity, Edit::Reset, &capture);
        assert_eq!(editor.crop.regions, capture.defaultregions);
    }

    #[test]
    fn exact_sizes_reset_and_identity_follow_native_geometry() {
        let mut capture = screen_editing().capture;
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!(editor.crop.region, capture.committed);
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        for invalid in ["", "0", "1.5", "-1", "4294967296", "1025"] {
            edit(editor, Edit::Width(invalid.into()));
            assert!(edit(editor, Edit::Apply).is_none());
        }
        let mut corner = capture.committed.clone();
        corner.x = capture.sourceextent.width - corner.width;
        corner.y = capture.sourceextent.height - corner.height;
        edit(editor, Edit::Drag(corner));
        edit(editor, Edit::Width(capture.maximumcrop.width.to_string()));
        edit(editor, Edit::Height(capture.maximumcrop.height.to_string()));
        let crop = edit(editor, Edit::Apply).unwrap();
        assert_eq!(
            crop.region.x + crop.region.width,
            capture.sourceextent.width
        );
        assert_eq!(
            crop.region.y + crop.region.height,
            capture.sourceextent.height
        );
        edit(editor, Edit::Reset);
        assert_eq!(editor.crop.region, capture.defaultcrop);
        Editor::sync(&mut draft, Some(&capture));
        assert_eq!(draft.as_ref().unwrap().crop.region, capture.defaultcrop);
        let old = capture.identity.clone();
        for new in [
            LiveGeometryIdentity {
                session: old.session,
                generation: old.generation + 1,
            },
            LiveGeometryIdentity {
                session: old.session + 1,
                generation: old.generation,
            },
        ] {
            capture.identity = new;
            Editor::sync(&mut draft, Some(&capture));
            let editor = draft.as_mut().unwrap();
            assert_eq!(editor.crop.region, capture.committed);
            assert!(editor.edit(&old, Edit::Apply, &capture).is_none());
            editor.edit(&capture.identity, Edit::Reset, &capture);
        }
        Editor::sync(&mut draft, None);
        assert!(draft.is_none());
    }

    #[test]
    fn drag_capture_ends_on_outside_release_focus_loss_or_source_replacement() {
        let mut capture = screen_editing().capture;
        let surface = physical_surface(physical_frame(1, 10, 11, 931, 522));
        let bounds = Rectangle::with_size(Size::new(800.0, 500.0));
        let region = capture.committed.clone();
        let mut drag = None;
        let send = |overlay: &Overlay<'_>, drag: &mut Option<Drag>, event: Event, point: Point| {
            let mut messages = Vec::new();
            overlay.input(
                drag,
                &event,
                bounds,
                mouse::Cursor::Available(point),
                bounds,
                &mut Shell::new(
                    &iced::window::Headless,
                    iced_runtime::core::shell::Waker::new(|| {}),
                    &mut messages,
                ),
            );
            messages
        };
        for end in [
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            Event::Window(iced::window::Event::Unfocused),
            Event::Mouse(mouse::Event::CursorLeft),
        ] {
            let overlay = Overlay {
                region: &region,
                regions: &[],
                selected: 0,
                capture: &capture,
                surface,
                enabled: true,
            };
            let center = overlay.rectangles(bounds).unwrap().1.center();
            assert!(
                send(
                    &overlay,
                    &mut drag,
                    Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                    center
                )
                .is_empty()
            );
            assert!(drag.is_some());
            let outside = Point::new(-20.0, -20.0);
            let release = matches!(end, Event::Mouse(mouse::Event::ButtonReleased(_)));
            assert_eq!(!send(&overlay, &mut drag, end, outside).is_empty(), release);
            assert!(drag.is_none());
        }
        drag = Some(Drag {
            identity: capture.identity.clone(),
            region: region.clone(),
            handle: MOVE,
            origin: (3.0, 7.0),
        });
        capture.identity.session += 1;
        let overlay = Overlay {
            region: &region,
            regions: &[],
            selected: 0,
            capture: &capture,
            surface,
            enabled: true,
        };
        let messages = send(
            &overlay,
            &mut drag,
            Event::Mouse(mouse::Event::CursorMoved {
                position: Point::ORIGIN,
            }),
            Point::ORIGIN,
        );
        assert!(drag.is_none() && messages.is_empty());
    }

    #[test]
    fn preview_letterbox_and_dpi_share_the_drawable_pixel_boundaries() {
        let capture = screen_editing().capture;
        let surface = physical_surface(physical_frame(1, 10, 11, 931, 522));
        let overlay = Overlay {
            region: &capture.committed,
            regions: &[],
            selected: 0,
            capture: &capture,
            surface,
            enabled: true,
        };
        let logical = Rectangle {
            x: 23.5,
            y: 18.0,
            width: 701.0,
            height: 550.0,
        };
        let (image, region) = overlay.rectangles(logical).unwrap();
        assert!(image.y > logical.y);
        let extent = (capture.sourceextent.width, capture.sourceextent.height);
        for scale in [1.0, 1.25, 2.0] {
            let (pixels, rect) = overlay
                .rectangles(presentation_surface::physical_bounds(logical, scale))
                .unwrap();
            assert!((pixels.y - image.y * scale).abs() < 0.001);
            for (logical_handle, physical_handle) in HANDLES
                .iter()
                .map(|handle| (handle.point(region), handle.point(rect)))
            {
                let logical = presentation_surface::source_boundary(image, logical_handle, extent);
                let physical =
                    presentation_surface::source_boundary(pixels, physical_handle, extent);
                assert!(
                    (logical.0 - physical.0).abs() < 0.001
                        && (logical.1 - physical.1).abs() < 0.001
                );
            }
        }
        let (x, y) =
            presentation_surface::source_boundary(image, Point::new(region.x, region.y), extent);
        assert_eq!(
            (x.round() as u32, y.round() as u32),
            (capture.committed.x, capture.committed.y)
        );
        let (x, y) = presentation_surface::source_boundary(
            image,
            Point::new(image.x + image.width + 10.0, 0.0),
            extent,
        );
        assert_eq!((x as u32, y as u32), (extent.0, 0));
    }
}
