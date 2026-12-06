use super::Message;
use crate::fluent_theme::{Element, Theme};
use crate::generated::{LiveCaptureFacts, LiveCrop, LiveGeometryIdentity, VisualRegion};
use crate::presentation_surface::{self, Surface};
use iced::advanced::{Layout, Renderer as _, Shell, Widget, layout, mouse, renderer, widget};
use iced::widget::{button, column, container, row, text, text_input};
use iced::{Border, Color, Event, Fill, Length, Point, Rectangle, Size};

pub(crate) const PREVIEW_ID: &str = "live.crop.preview";

#[derive(Debug, Clone)]
pub enum Edit {
    Width(String),
    Height(String),
    Drag(VisualRegion),
    Center,
    Reset,
    Apply,
}

pub(super) struct Editor {
    crop: LiveCrop,
    width: String,
    height: String,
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
        let region = capture.committed.clone();
        *editor = Some(Self {
            width: region.width.to_string(),
            height: region.height.to_string(),
            crop: LiveCrop {
                identity: capture.identity.clone(),
                region,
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
            Edit::Reset => self.replace(capture.defaultcrop.clone()),
            Edit::Apply if self.valid(capture) => return Some(self.crop.clone()),
            _ => {}
        }
        None
    }

    pub(super) fn controls<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        enabled: bool,
    ) -> Element<'a, Message> {
        let message = move |edit| Message::Crop(capture.identity.clone(), edit);
        row![
            column![
                text("Width (px)"),
                text_input("Width", &self.width)
                    .id("live.crop.width")
                    .on_input_maybe(enabled.then_some(move |value| message(Edit::Width(value))))
                    .width(95)
            ],
            column![
                text("Height (px)"),
                text_input("Height", &self.height)
                    .id("live.crop.height")
                    .on_input_maybe(enabled.then_some(move |value| message(Edit::Height(value))))
                    .width(95)
            ],
            container(button("Center").on_press_maybe(enabled.then(|| message(Edit::Center))))
                .id("live.crop.center"),
            container(
                button("Reset to default").on_press_maybe(enabled.then(|| message(Edit::Reset)))
            )
            .id("live.crop.reset"),
            container(
                button("Apply")
                    .style(crate::fluent_theme::button_primary)
                    .on_press_maybe((enabled && self.valid(capture)).then(|| message(Edit::Apply)))
            )
            .id("live.crop.apply"),
        ]
        .spacing(8)
        .align_y(iced::Bottom)
        .wrap()
        .into()
    }

    pub(super) fn overlay<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        surface: Surface,
        enabled: bool,
    ) -> Element<'a, Message> {
        Element::new(Overlay {
            region: &self.crop.region,
            capture,
            surface,
            enabled,
        })
    }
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

#[derive(Clone, Copy, Debug, PartialEq)]
enum Edge {
    Near,
    Middle,
    Far,
}
use Edge::{Far, Middle, Near};

#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) struct Handle(Edge, Edge);

const HANDLES: [(Handle, &str); 8] = [
    (Handle(Near, Near), "live.crop.handle.nw"),
    (Handle(Middle, Near), "live.crop.handle.n"),
    (Handle(Far, Near), "live.crop.handle.ne"),
    (Handle(Far, Middle), "live.crop.handle.e"),
    (Handle(Far, Far), "live.crop.handle.se"),
    (Handle(Middle, Far), "live.crop.handle.s"),
    (Handle(Near, Far), "live.crop.handle.sw"),
    (Handle(Near, Middle), "live.crop.handle.w"),
];
const MOVE: Handle = Handle(Middle, Middle);
const HANDLE_RADIUS: f32 = 4.0;

pub(crate) fn handle_rectangles(crop: Rectangle) -> impl Iterator<Item = Rectangle> {
    HANDLES.into_iter().map(move |(handle, _)| handle.bounds(crop))
}

impl Edge {
    fn position(self, origin: f32, size: f32) -> f32 {
        match self {
            Near => origin,
            Middle => origin + size / 2.0,
            Far => origin + size,
        }
    }

    fn adjust(
        self,
        moving: bool,
        start: u32,
        length: u32,
        extent: u32,
        maximum: u32,
        delta: i64,
    ) -> (u32, u32) {
        let (start, length, extent, maximum) = (
            i64::from(start),
            i64::from(length),
            i64::from(extent),
            i64::from(maximum),
        );
        let end = start + length;
        let (start, length) = match self {
            Near => {
                let next = (start + delta).clamp((end - maximum).max(0), end - 1);
                (next, end - next)
            }
            Far => (
                start,
                (length + delta).clamp(1, maximum.min(extent - start)),
            ),
            Middle if moving => ((start + delta).clamp(0, extent - length), length),
            Middle => (start, length),
        };
        (start as u32, length as u32)
    }
}

impl Handle {
    fn point(self, rect: Rectangle) -> Point {
        Point::new(
            self.0.position(rect.x, rect.width),
            self.1.position(rect.y, rect.height),
        )
    }

    fn bounds(self, crop: Rectangle) -> Rectangle {
        let point = self.point(crop);
        Rectangle {
            x: point.x - HANDLE_RADIUS,
            y: point.y - HANDLE_RADIUS,
            width: HANDLE_RADIUS * 2.0,
            height: HANDLE_RADIUS * 2.0,
        }
    }

    pub(super) fn hit(rect: Rectangle, point: Point) -> Option<Self> {
        let edge = |position: f32, start: f32, length: f32| {
            let near = (position - start).abs();
            let far = (position - start - length).abs();
            // Keep the interior reachable even for tiny on-screen rectangles.
            let radius = (length * 0.25).min(HANDLE_RADIUS + 2.0);
            if near <= radius && near <= far {
                Near
            } else if far <= radius {
                Far
            } else {
                Middle
            }
        };
        if !rect.expand(HANDLE_RADIUS + 2.0).contains(point) {
            return None;
        }
        let part = Self(
            edge(point.x, rect.x, rect.width),
            edge(point.y, rect.y, rect.height),
        );
        (part != MOVE || rect.contains(point)).then_some(part)
    }

    fn interaction(self) -> mouse::Interaction {
        match self {
            Self(Middle, Middle) => mouse::Interaction::Grab,
            Self(Middle, _) => mouse::Interaction::ResizingVertically,
            Self(_, Middle) => mouse::Interaction::ResizingHorizontally,
            Self(Near, Near) | Self(Far, Far) => mouse::Interaction::ResizingDiagonallyDown,
            _ => mouse::Interaction::ResizingDiagonallyUp,
        }
    }
}

pub(super) struct Drag {
    identity: LiveGeometryIdentity,
    handle: Handle,
    origin: (f32, f32),
    region: VisualRegion,
}

impl Drag {
    pub(super) fn new(identity: LiveGeometryIdentity, handle: Handle, origin:(f32,f32), region:VisualRegion) -> Self { Self{identity, handle, origin,region} }
    fn region_at(&self, point: (f32, f32), facts:&LiveCaptureFacts) -> VisualRegion {
        self.bounded_region(point, &facts.sourceextent, &facts.maximumcrop)
    }
    pub(super) fn bounded_region(&self, point: (f32, f32), extent:&crate::generated::VisualExtent, maximum:&crate::generated::VisualExtent) -> VisualRegion {
        let moving = self.handle == MOVE;
        let (x, width) = self.handle.0.adjust(
            moving,
            self.region.x,
            self.region.width,
            extent.width,
            maximum.width,
            (point.0 - self.origin.0).round() as i64,
        );
        let (y, height) = self.handle.1.adjust(
            moving,
            self.region.y,
            self.region.height,
            extent.height,
            maximum.height,
            (point.1 - self.origin.1).round() as i64,
        );
        VisualRegion {
            x,
            y,
            width,
            height,
        }
    }
}

struct Overlay<'a> {
    region: &'a VisualRegion,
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
            for (handle, id) in HANDLES {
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
                if bounds.width > 0.0 && bounds.height > 0.0 {
                    renderer.fill_quad(
                        renderer::Quad {
                            bounds,
                            ..Default::default()
                        },
                        Color::from_rgba(0.0, 0.0, 0.0, 0.56),
                    );
                }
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
            for (handle, _) in HANDLES {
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

    #[test]
    fn eight_handles_anchor_the_opposing_boundary_and_moving_preserves_size() {
        let capture = screen_editing().capture;
        let rect = capture.committed.clone();
        let bounds = Rectangle {
            x: rect.x as f32,
            y: rect.y as f32,
            width: rect.width as f32,
            height: rect.height as f32,
        };
        for handle in HANDLES.into_iter().map(|(handle, _)| handle).chain([MOVE]) {
            assert_eq!(Handle::hit(bounds, handle.point(bounds)), Some(handle));
            let drag = Drag {
                identity: capture.identity.clone(),
                handle,
                origin: (10.0, 10.0),
                region: rect.clone(),
            };
            let result = drag.region_at((27.0, 1.0), &capture);
            let left = if handle.0 == Near || handle == MOVE {
                17
            } else {
                0
            };
            let right = if handle.0 == Far || handle == MOVE {
                17
            } else {
                0
            };
            let top = if handle.1 == Near || handle == MOVE {
                9
            } else {
                0
            };
            let bottom = if handle.1 == Far || handle == MOVE {
                9
            } else {
                0
            };
            assert_eq!((result.x, result.y), (rect.x + left, rect.y - top));
            assert_eq!(
                (result.x + result.width, result.y + result.height),
                (rect.x + rect.width + right, rect.y + rect.height - bottom)
            );
            assert_eq!(drag.region_at(drag.origin, &capture), rect);
            for extreme in [(0.0, u32::MAX as f32), (u32::MAX as f32, 0.0)] {
                let result = drag.region_at(extreme, &capture);
                assert!(presentation_surface::metadata::valid_region(
                    &result,
                    &capture.sourceextent
                ));
                assert!(
                    result.width <= capture.maximumcrop.width
                        && result.height <= capture.maximumcrop.height
                );
            }
        }
        assert_eq!(
            Near.adjust(false, u32::MAX - 10, 10, u32::MAX, 100, 900),
            (u32::MAX - 1, 1)
        );
        assert_eq!(Far.adjust(false, 20, 10, u32::MAX, u32::MAX, -900), (20, 1));
        assert_eq!(
            Middle.adjust(true, 8, 10, u32::MAX, 100, i64::from(u32::MAX)),
            (u32::MAX - 10, 10)
        );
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
                .map(|(handle, _)| (handle.point(region), handle.point(rect)))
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
            presentation_surface::source_boundary(image, Handle(Near, Near).point(region), extent);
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
