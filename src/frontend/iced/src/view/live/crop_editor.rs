use super::Message;
use crate::fluent_theme::{Element, Theme};
use crate::generated::{
    LiveCaptureFacts, LiveCaptureMode, LiveCrop, LiveCropPlacement, LiveGeometryIdentity,
    VisualExtent, VisualRegion,
};
use crate::presentation_surface::{
    self, Surface,
    geometry::{HANDLES, Handle, MOVE},
};
use iced::advanced::{Layout, Renderer as _, Shell, Widget, layout, mouse, renderer, widget};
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

enum Draft {
    Resolved(VisualRegion),
    Unresolved(LiveCropPlacement),
}

impl Draft {
    fn resolve(placement: LiveCropPlacement, source: &VisualExtent) -> Self {
        let width = placement.extent.width;
        let height = placement.extent.height;
        match (
            position(placement.x, width, source.width),
            position(placement.y, height, source.height),
        ) {
            (Some(x), Some(y)) => Self::Resolved(VisualRegion {
                x,
                y,
                width,
                height,
            }),
            _ => Self::Unresolved(placement),
        }
    }

    fn region(&self) -> Option<&VisualRegion> {
        match self {
            Self::Resolved(region) => Some(region),
            Self::Unresolved(_) => None,
        }
    }

    fn admitted(&self, capture: &LiveCaptureFacts) -> Option<&VisualRegion> {
        self.region().filter(|region| admitted(region, capture))
    }
}

pub(super) struct Editor {
    identity: LiveGeometryIdentity,
    mode: LiveCaptureMode,
    drafts: Vec<Draft>,
    selected: usize,
    width: String,
    height: String,
    x: String,
    y: String,
}

fn intersects(a: &VisualRegion, b: &VisualRegion) -> bool {
    a.x < b.x.saturating_add(b.width)
        && b.x < a.x.saturating_add(a.width)
        && a.y < b.y.saturating_add(b.height)
        && b.y < a.y.saturating_add(a.height)
}

impl Editor {
    pub(super) fn sync(editor: &mut Option<Self>, capture: Option<&LiveCaptureFacts>) {
        let Some(capture) = capture.filter(|facts| {
            facts.identity.session != 0
                && facts.sourceextent.width > 0
                && facts.sourceextent.height > 0
        }) else {
            *editor = None;
            return;
        };
        let retained = editor
            .as_ref()
            .filter(|editor| editor.identity == capture.identity);
        let regions = if capture.fullsource {
            &[][..]
        } else {
            capture.regions.as_slice()
        };
        if retained.is_some_and(|editor| {
            editor.mode == capture.mode
                && (capture.mode == LiveCaptureMode::Editing
                    || editor
                        .drafts
                        .iter()
                        .map(Draft::region)
                        .eq(regions.iter().map(Some)))
        }) {
            return;
        }
        let mut draft = Self {
            identity: capture.identity.clone(),
            mode: capture.mode,
            drafts: Vec::new(),
            selected: retained.map_or(0, |editor| editor.selected),
            width: String::new(),
            height: String::new(),
            x: String::new(),
            y: String::new(),
        };
        draft.restore(capture, regions);
        draft.refresh_fields(capture);
        *editor = Some(draft);
    }

    fn restore(&mut self, capture: &LiveCaptureFacts, regions: &[VisualRegion]) {
        self.drafts.clear();
        if capture.croprefusal.is_some() {
            self.drafts.extend(
                capture
                    .rejectedplacements
                    .iter()
                    .cloned()
                    .map(|placement| Draft::resolve(placement, &capture.sourceextent)),
            );
        } else {
            self.drafts
                .extend(regions.iter().cloned().map(Draft::Resolved));
        }
        self.selected = self.selected.min(self.drafts.len().saturating_sub(1));
    }

    fn refresh_fields(&mut self, capture: &LiveCaptureFacts) {
        let Some(draft) = self.drafts.get(self.selected) else {
            self.width.clear();
            self.height.clear();
            self.x.clear();
            self.y.clear();
            return;
        };
        let (width, height, x, y) = match draft {
            Draft::Resolved(region) => (
                region.width,
                region.height,
                offset(region.x, region.width, capture.sourceextent.width),
                offset(region.y, region.height, capture.sourceextent.height),
            ),
            Draft::Unresolved(placement) => (
                placement.extent.width,
                placement.extent.height,
                i64::from(placement.x),
                i64::from(placement.y),
            ),
        };
        if self.width.parse() != Ok(width) {
            self.width = width.to_string();
        }
        if self.height.parse() != Ok(height) {
            self.height = height.to_string();
        }
        self.x = x.to_string();
        self.y = y.to_string();
    }

    fn valid(&self, capture: &LiveCaptureFacts) -> bool {
        if self.identity != capture.identity || self.drafts.len() > capture.maximumregions as usize
        {
            return false;
        }
        if self.drafts.is_empty() {
            return capture.sourceextent.width <= capture.maximumcrop.width
                && capture.sourceextent.height <= capture.maximumcrop.height;
        }
        let Some(region) = self.drafts[self.selected].region() else {
            return false;
        };
        let (mut left, mut top) = (capture.sourceextent.width, capture.sourceextent.height);
        let (mut right, mut bottom) = (0, 0);
        for (index, draft) in self.drafts.iter().enumerate() {
            let Some(crop) = draft.admitted(capture) else {
                return false;
            };
            if self.drafts[..index]
                .iter()
                .filter_map(Draft::region)
                .any(|other| intersects(crop, other))
            {
                return false;
            }
            left = left.min(crop.x);
            top = top.min(crop.y);
            right = right.max(crop.x + crop.width);
            bottom = bottom.max(crop.y + crop.height);
        }
        right - left <= capture.maximumcrop.width
            && bottom - top <= capture.maximumcrop.height
            && self.width.parse() == Ok(region.width)
            && self.height.parse() == Ok(region.height)
            && self.x.parse() == Ok(offset(region.x, region.width, capture.sourceextent.width))
            && self.y.parse() == Ok(offset(region.y, region.height, capture.sourceextent.height))
    }

    pub(super) fn edit(
        &mut self,
        identity: &LiveGeometryIdentity,
        edit: Edit,
        capture: &LiveCaptureFacts,
    ) -> Option<LiveCrop> {
        if &self.identity != identity
            || identity != &capture.identity
            || capture.mode != LiveCaptureMode::Editing
        {
            return None;
        }
        let count = self.drafts.len();
        let source = &capture.sourceextent;
        match (edit, self.drafts.get_mut(self.selected)) {
            (Edit::Select(index), _) if index < count => self.selected = index,
            (Edit::Add, current) if count < capture.maximumregions as usize => {
                let new = match current {
                    Some(draft) => draft.region()?,
                    None => &capture.defaultcrop,
                };
                if !admitted(new, capture) {
                    return None;
                }
                let new = Draft::Resolved(new.clone());
                self.drafts.push(new);
                self.selected = count;
            }
            (Edit::Remove, Some(_)) => {
                self.drafts.remove(self.selected);
                self.selected = self.selected.min(self.drafts.len().saturating_sub(1));
            }
            (Edit::Reset, _) => {
                self.selected = 0;
                self.restore(capture, &capture.defaultregions);
            }
            (Edit::Drag(replacement), Some(Draft::Resolved(region)))
                if admitted(&replacement, capture) =>
            {
                *region = replacement;
            }
            (Edit::Center, Some(Draft::Resolved(region))) => {
                region.x = (source.width - region.width) / 2;
                region.y = (source.height - region.height) / 2;
            }
            (Edit::Apply, _) => {
                if !self.valid(capture) {
                    return None;
                }
                let mut regions = Vec::with_capacity(count);
                for draft in &self.drafts {
                    regions.push(draft.region()?.clone());
                }
                return Some(LiveCrop {
                    identity: self.identity.clone(),
                    regions,
                });
            }
            (change, Some(draft)) => {
                match change {
                    Edit::X(value) => {
                        self.x = value;
                        if let Draft::Resolved(region) = draft
                            && let Some(x) =
                                position(self.x.parse().ok()?, region.width, source.width)
                        {
                            region.x = x;
                        }
                    }
                    Edit::Y(value) => {
                        self.y = value;
                        if let Draft::Resolved(region) = draft
                            && let Some(y) =
                                position(self.y.parse().ok()?, region.height, source.height)
                        {
                            region.y = y;
                        }
                    }
                    Edit::Width(value) => {
                        self.width = value;
                        if let Draft::Resolved(region) = draft
                            && let Some(width) =
                                dimension(&self.width, capture.maximumcrop.width, source.width)
                        {
                            region.width = width;
                            region.x = region.x.min(source.width - width);
                            self.x = offset(region.x, width, source.width).to_string();
                        }
                    }
                    Edit::Height(value) => {
                        self.height = value;
                        if let Draft::Resolved(region) = draft
                            && let Some(height) =
                                dimension(&self.height, capture.maximumcrop.height, source.height)
                        {
                            region.height = height;
                            region.y = region.y.min(source.height - height);
                            self.y = offset(region.y, height, source.height).to_string();
                        }
                    }
                    Edit::Center => {
                        self.x = "0".into();
                        self.y = "0".into();
                    }
                    _ => return None,
                }
                if matches!(draft, Draft::Unresolved(_)) {
                    let placement = LiveCropPlacement {
                        x: self.x.parse().ok()?,
                        y: self.y.parse().ok()?,
                        extent: VisualExtent {
                            width: self.width.parse().ok()?,
                            height: self.height.parse().ok()?,
                        },
                    };
                    *draft = Draft::resolve(placement, source);
                }
                return None;
            }
            _ => return None,
        }
        self.refresh_fields(capture);
        None
    }

    pub(super) fn overlay<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        surface: Surface,
        enabled: bool,
    ) -> Element<'a, Message> {
        if !self
            .drafts
            .iter()
            .any(|draft| draft.admitted(capture).is_some())
        {
            return iced::widget::space().width(Fill).height(Fill).into();
        }
        Element::new(Overlay {
            drafts: &self.drafts,
            selected: self.selected,
            capture,
            surface,
            enabled,
        })
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct CropChoice {
    pub(crate) index: Option<usize>,
}

impl CropChoice {
    fn new(index: usize) -> Self {
        Self { index: Some(index) }
    }
}

pub(crate) struct CropStrip<'a> {
    pub(crate) identity: Option<(u64, u64)>,
    pub(crate) selected: Option<CropChoice>,
    pub(crate) fields: Option<CropFields<'a>>,
    pub(crate) chooser: bool,
    pub(crate) editable: bool,
    pub(crate) editing: bool,
    pub(crate) processing: bool,
    pub(crate) valid: bool,
    pub(crate) add: bool,
    pub(crate) remove: bool,
    pub(crate) undo: bool,
    pub(crate) begin: bool,
    pub(crate) height: f32,
    pub(crate) selector_width: f32,
    pub(crate) field_width: f32,
}

pub(crate) struct CropFields<'a> {
    pub(crate) width: &'a str,
    pub(crate) height: &'a str,
    pub(crate) x: &'a str,
    pub(crate) y: &'a str,
}

impl crate::studio::Page for CropStrip<'_> {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Live;
}

pub(super) fn strip<'a>(
    model: &'a crate::view_model::ApplicationModel,
    editor: Option<&'a Editor>,
    preview_ready: bool,
    text_size: f32,
) -> Element<'a, Message> {
    use crate::studio::crop_strip::{self, Action};
    let capture = model
        .live_snapshot
        .as_ref()
        .filter(|s| s.running)
        .map(|s| &s.capture);
    let editor = editor
        .zip(capture)
        .filter(|(e, c)| e.identity == c.identity);
    let editable = preview_ready && model.live_crop_available(LiveCaptureMode::Editing);
    let cancel = model.live_cancel_available();
    let count = editor.map_or(0, |(e, _)| e.drafts.len());
    let selected = editor.filter(|_| count > 0).map(|(e, _)| e);
    let mut choices = Vec::with_capacity(if editable { count } else { 0 } + usize::from(cancel));
    if editable {
        choices.extend((0..count).map(CropChoice::new));
    }
    if cancel {
        choices.push(CropChoice { index: None });
    }
    let strip = CropStrip {
        identity: capture.map(|facts| (facts.identity.session, facts.identity.generation)),
        selected: selected.map(|e| CropChoice::new(e.selected)),
        fields: selected.map(|e| CropFields {
            width: &e.width,
            height: &e.height,
            x: &e.x,
            y: &e.y,
        }),
        chooser: editable || cancel,
        editable,
        editing: editor.is_some_and(|(_, c)| c.mode == LiveCaptureMode::Editing),
        processing: capture.is_some_and(|c| c.mode == LiveCaptureMode::Processing),
        valid: editor.is_some_and(|(e, c)| e.valid(c)),
        add: editable && editor.is_some_and(|(_, c)| count < c.maximumregions as usize),
        remove: editable && count > 0,
        undo: model.live_undo_available(),
        begin: model.live_crop_available(LiveCaptureMode::Processing),
        height: (text_size * 1.5 + 12.0).max(42.0),
        selector_width: (text_size * 8.5).max(122.0),
        field_width: (text_size * 3.2 + 8.0).max(48.0),
    };
    crop_strip::view(&crop_strip::State::default(), &strip, choices).map(move |action| {
        let change = match action {
            Action::CropEdit(edit) => edit,
            Action::CropChoose(CropChoice { index: Some(index) }) => Edit::Select(index),
            Action::CropChoose(CropChoice { index: None }) => return Message::CancelCrop,
            Action::CropBegin => return Message::BeginCrop,
            Action::CropUndo => return Message::UndoCrop,
        };
        Message::Crop(
            capture
                .expect("crop edit has capture geometry")
                .identity
                .clone(),
            change,
        )
    })
}

fn offset(position: u32, size: u32, source: u32) -> i64 {
    position as i64 - ((source - size) / 2) as i64
}
fn position(offset: i32, size: u32, source: u32) -> Option<u32> {
    if size == 0 {
        return None;
    }
    let remaining = source.checked_sub(size)?;
    let position = i64::from(offset).checked_add(i64::from(remaining / 2))?;
    u32::try_from(position)
        .ok()
        .filter(|&value| value <= remaining)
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
    drafts: &'a [Draft],
    selected: usize,
    capture: &'a LiveCaptureFacts,
    surface: Surface,
    enabled: bool,
}

impl Overlay<'_> {
    fn selected_region(&self) -> Option<&VisualRegion> {
        self.drafts.get(self.selected)?.admitted(self.capture)
    }

    fn project(&self, image: Rectangle, region: &VisualRegion) -> Rectangle {
        let scale_x = image.width / self.capture.sourceextent.width as f32;
        let scale_y = image.height / self.capture.sourceextent.height as f32;
        Rectangle {
            x: image.x + region.x as f32 * scale_x,
            y: image.y + region.y as f32 * scale_y,
            width: region.width as f32 * scale_x,
            height: region.height as f32 * scale_y,
        }
    }

    fn rectangles(&self, bounds: Rectangle) -> Option<(Rectangle, Rectangle)> {
        let image = self.surface.fitted_bounds(bounds)?;
        Some((image, self.project(image, self.selected_region()?)))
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
        let selected = self.selected_region();
        if !self.enabled
            || selected.is_none()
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
        let Some(image) = self.surface.fitted_bounds(bounds) else {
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
                if let Some(region) = selected
                    && let Some(point) = cursor.position()
                    && let Some(handle) = Handle::hit(self.project(image, region), point)
                {
                    *drag = Some(Drag {
                        identity: self.capture.identity.clone(),
                        handle,
                        origin: presentation_surface::source_boundary(image, point, extent),
                        region: region.clone(),
                    });
                } else if let Some(point) = cursor.position_over(image) {
                    let (x, y) = presentation_surface::source_boundary(image, point, extent);
                    if let Some(index) = self.drafts.iter().position(|draft| {
                        draft.admitted(self.capture).is_some_and(|r| {
                            x >= r.x as f32
                                && y >= r.y as f32
                                && x < (r.x + r.width) as f32
                                && y < (r.y + r.height) as f32
                        })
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
                    if Some(&region) != selected {
                        shell.publish(Message::Crop(active.identity.clone(), Edit::Drag(region)));
                    }
                }
                if matches!(event, Event::Mouse(mouse::Event::ButtonReleased(_))) {
                    *drag = None;
                }
                shell.capture_event();
            }
            Event::Mouse(mouse::Event::ButtonPressed(_) | mouse::Event::ButtonReleased(_))
                if over =>
            {
                shell.capture_event()
            }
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
        if !self.enabled || self.selected_region().is_none() {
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
        let Some(image) = self.surface.fitted_bounds(layout.bounds()) else {
            return;
        };
        let Some(clip) = viewport.intersection(&layout.bounds()) else {
            return;
        };
        renderer.with_layer(clip, |renderer| {
            for (index, draft) in self.drafts.iter().enumerate() {
                if index == self.selected {
                    continue;
                }
                let Some(region) = draft.admitted(self.capture) else {
                    continue;
                };
                renderer.fill_quad(
                    renderer::Quad {
                        bounds: self.project(image, region),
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
            let Some(region) = self.selected_region() else {
                return;
            };
            let crop = self.project(image, region);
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
                if self.drafts.len() <= 1 && bounds.width > 0.0 && bounds.height > 0.0 {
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
        capture.regions = crate::view_model::test_support::offset_live_crops();
        capture.regions[1].x = 312;
        capture.regions[2].x = 1176;
        capture.defaultregions = capture.regions.clone();
        capture.committed = VisualRegion {
            x: 312,
            y: 274,
            width: 1296,
            height: 482,
        };
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!((&editor.x[..], &editor.y[..]), ("0", "-50"));
        editor.edit(&capture.identity, Edit::Select(1), &capture);
        for edit in [
            Edit::X("-410".into()),
            Edit::Center,
            Edit::Drag(capture.regions[0].clone()),
        ] {
            editor.edit(&capture.identity, edit, &capture);
            assert!(
                editor
                    .edit(&capture.identity, Edit::Apply, &capture)
                    .is_none()
            );
        }
        editor.edit(&capture.identity, Edit::X("-450".into()), &capture);
        let applied = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(applied.regions[1].x, 294);
        assert_eq!(applied.regions[0], capture.regions[0]);
        assert_eq!(applied.regions[2], capture.regions[2]);
        // Each rectangle fits, but their horizontal span now covers 1314 pixels.
        capture.maximumcrop.width = 1313;
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .is_none()
        );
        capture.maximumcrop.width = 1314;
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .is_some()
        );
        editor.edit(&capture.identity, Edit::Add, &capture);
        assert_eq!(editor.drafts.len(), 4);
        assert_eq!(editor.selected, 3);
        assert_eq!(editor.drafts[3].region(), Some(&applied.regions[1]));
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .is_none()
        );
        editor.edit(&capture.identity, Edit::Remove, &capture);
        assert_eq!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .unwrap()
                .regions,
            applied.regions
        );
        editor.edit(&capture.identity, Edit::Reset, &capture);
        let reset = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(reset.regions, capture.defaultregions);

        capture.identity.generation += 1;
        capture.regions.truncate(1);
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        let singleton = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(singleton.regions, capture.regions);
        editor.edit(&capture.identity, Edit::Remove, &capture);
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert!(editor.drafts.is_empty());
        assert!(
            editor.width.is_empty()
                && editor.height.is_empty()
                && editor.x.is_empty()
                && editor.y.is_empty()
        );
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .is_none()
        );
        capture.maximumcrop = capture.sourceextent.clone();
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .unwrap()
                .regions
                .is_empty()
        );
        editor.edit(&capture.identity, Edit::Add, &capture);
        let added = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(
            added.regions.as_slice(),
            std::slice::from_ref(&capture.defaultcrop)
        );
    }

    #[test]
    fn full_source_and_rejected_signed_layouts_keep_their_authored_meaning() {
        let mut capture = screen_editing().capture;
        capture.maximumcrop = capture.sourceextent.clone();
        capture.fullsource = true;
        capture.defaultregions.clear();
        capture.regions = vec![VisualRegion {
            x: 0,
            y: 0,
            width: capture.sourceextent.width,
            height: capture.sourceextent.height,
        }];
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .unwrap()
                .regions
                .is_empty()
        );

        capture.identity.generation += 1;
        capture.fullsource = false;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!(
            editor
                .edit(&capture.identity, Edit::Apply, &capture)
                .unwrap()
                .regions,
            capture.regions
        );

        capture.identity.generation += 1;
        capture.croprefusal = Some("Outside the source".into());
        capture.regions.clear();
        capture.rejectedplacements = vec![LiveCropPlacement {
            x: i32::MIN,
            y: 29,
            extent: VisualExtent {
                width: u32::MAX,
                height: 500,
            },
        }];
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        assert_eq!((&editor.x[..], &editor.y[..]), ("-2147483648", "29"));
        assert_eq!(editor.width, "4294967295");
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Width("500".into()));
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Center);
        let corrected = edit(editor, Edit::Apply).unwrap();
        assert_eq!(
            corrected.regions[0].x,
            (capture.sourceextent.width - 500) / 2
        );
        edit(editor, Edit::Reset);
        assert_eq!(editor.width, "4294967295");
        assert!(edit(editor, Edit::Apply).is_none());
    }

    #[test]
    fn refused_empty_request_resets_to_full_source_even_with_a_saved_rectangle() {
        let mut capture = screen_editing().capture;
        capture.fullsource = true;
        capture.croprefusal = Some(String::new());
        capture.regions.clear();
        assert!(!capture.defaultregions.is_empty());
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        assert!(editor.drafts.is_empty());
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Add);
        assert_eq!(
            edit(editor, Edit::Apply).unwrap().regions,
            capture.defaultregions
        );
        edit(editor, Edit::Reset);
        assert!(editor.drafts.is_empty());
        assert!(edit(editor, Edit::Apply).is_none());
    }

    #[test]
    fn mixed_saved_crops_keep_signed_offsets_and_order_until_all_interiors_are_disjoint() {
        let mut capture = screen_editing().capture;
        capture.sourceextent = VisualExtent {
            width: 100,
            height: 100,
        };
        capture.maximumcrop = capture.sourceextent.clone();
        capture.croprefusal = Some("Outside the source".into());
        capture.regions.clear();
        let placement = |x, width| LiveCropPlacement {
            x,
            y: 0,
            extent: VisualExtent { width, height: 10 },
        };
        capture.rejectedplacements = vec![
            placement(i32::MIN, 10),
            placement(0, 10),
            placement(i32::MAX, 0),
        ];
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!(editor.x, i32::MIN.to_string());
        edit(editor, Edit::X("-10".into()));
        edit(editor, Edit::Select(2));
        assert_eq!(editor.x, i32::MAX.to_string());
        assert_eq!(editor.width, "0");
        edit(editor, Edit::X("-".into()));
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        assert_eq!(editor.selected, 2);
        assert_eq!(editor.x, "-");
        edit(editor, Edit::X("10".into()));
        assert!(editor.drafts[2].region().is_none());
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Width("10".into()));
        let touching = edit(editor, Edit::Apply).unwrap();
        assert_eq!(
            touching.regions.iter().map(|r| r.x).collect::<Vec<_>>(),
            [35, 45, 55]
        );
        edit(editor, Edit::X("9".into()));
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Reset);
        assert_eq!(editor.selected, 0);
        assert_eq!(editor.x, i32::MIN.to_string());
        assert!(edit(editor, Edit::Apply).is_none());
    }

    #[test]
    fn exact_sizes_reset_and_identity_follow_native_geometry() {
        let mut capture = screen_editing().capture;
        let mut draft = None;
        Editor::sync(&mut draft, Some(&capture));
        let editor = draft.as_mut().unwrap();
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        let initial = edit(editor, Edit::Apply).unwrap();
        assert_eq!(initial.regions, [capture.committed.clone()]);
        let initial_x = editor.x.clone();
        edit(editor, Edit::X("-".into()));
        edit(editor, Edit::Height(capture.committed.height.to_string()));
        assert!(edit(editor, Edit::Apply).is_none());
        assert_eq!(editor.x, "-");
        edit(editor, Edit::X(initial_x));
        assert!(edit(editor, Edit::Apply).is_some());
        for invalid in ["", "0", "1.5", "-1", "4294967296", "1025"] {
            edit(editor, Edit::Width(invalid.into()));
            assert!(edit(editor, Edit::Apply).is_none());
            assert_eq!(editor.width, invalid);
        }
        let mut corner = capture.committed.clone();
        corner.x = capture.sourceextent.width - corner.width;
        corner.y = capture.sourceextent.height - corner.height;
        edit(editor, Edit::Drag(corner));
        edit(editor, Edit::Width(capture.maximumcrop.width.to_string()));
        edit(editor, Edit::Height(capture.maximumcrop.height.to_string()));
        let crop = edit(editor, Edit::Apply).unwrap();
        assert_eq!(crop.regions.len(), 1);
        assert_eq!(
            crop.regions[0].x + crop.regions[0].width,
            capture.sourceextent.width
        );
        assert_eq!(
            crop.regions[0].y + crop.regions[0].height,
            capture.sourceextent.height
        );
        edit(editor, Edit::Reset);
        Editor::sync(&mut draft, Some(&capture));
        let reset = edit(draft.as_mut().unwrap(), Edit::Apply).unwrap();
        assert_eq!(reset.regions, [capture.defaultcrop.clone()]);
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
            assert_eq!(editor.drafts.len(), 1);
            assert_eq!(editor.drafts[0].region(), Some(&capture.committed));
            assert!(editor.edit(&old, Edit::Apply, &capture).is_none());
            editor.edit(&capture.identity, Edit::Reset, &capture);
        }
        Editor::sync(&mut draft, None);
        assert!(draft.is_none());
    }

    #[test]
    fn crop_body_selection_stops_at_the_fitted_image_edges() {
        let mut capture = screen_editing().capture;
        capture.sourceextent.width = 100;
        capture.sourceextent.height = 100;
        let drafts = [
            Draft::Unresolved(LiveCropPlacement {
                x: i32::MAX,
                y: 0,
                extent: capture.sourceextent.clone(),
            }),
            Draft::Resolved(VisualRegion {
                x: 0,
                y: 0,
                width: 20,
                height: 20,
            }),
            Draft::Resolved(VisualRegion {
                x: 70,
                y: 70,
                width: 10,
                height: 10,
            }),
        ];
        let mut overlay = Overlay {
            drafts: &drafts,
            selected: 2,
            capture: &capture,
            surface: physical_surface(physical_frame(1, 10, 11, 100, 100)),
            enabled: true,
        };
        for (size, inside) in [
            (Size::new(100., 200.), Point::new(10., 60.)),
            (Size::new(200., 100.), Point::new(60., 10.)),
        ] {
            let bounds = Rectangle::with_size(size);
            let mut messages = Vec::new();
            let mut shell = Shell::new(
                &iced::window::Headless,
                iced_runtime::core::shell::Waker::noop(),
                &mut messages,
            );
            for event in [
                Event::Mouse(mouse::Event::WheelScrolled {
                    delta: mouse::ScrollDelta::Pixels { x: 0.0, y: -60.0 },
                }),
                Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
                    iced::keyboard::Modifiers::CTRL,
                )),
                Event::Mouse(mouse::Event::WheelScrolled {
                    delta: mouse::ScrollDelta::Lines { x: 0.0, y: 1.0 },
                }),
            ] {
                overlay.input(
                    &mut None,
                    &event,
                    bounds,
                    mouse::Cursor::Available(inside),
                    bounds,
                    &mut shell,
                );
                assert!(!shell.is_event_captured());
            }
            assert!(messages.is_empty());
            let press = |overlay: &Overlay<'_>, point| {
                let mut messages = Vec::new();
                overlay.input(
                    &mut None,
                    &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                    bounds,
                    mouse::Cursor::Available(point),
                    bounds,
                    &mut Shell::new(
                        &iced::window::Headless,
                        iced_runtime::core::shell::Waker::noop(),
                        &mut messages,
                    ),
                );
                messages
            };
            for selected in [2, 0] {
                overlay.selected = selected;
                assert_eq!(overlay.rectangles(bounds).is_some(), selected == 2);
                assert!(press(&overlay, Point::new(10., 10.)).is_empty());
                assert!(matches!(
                    press(&overlay, inside).as_slice(),
                    [Message::Crop(_, Edit::Select(1))]
                ));
            }
        }
    }

    #[test]
    fn drag_capture_ends_on_outside_release_focus_loss_or_source_replacement() {
        let mut capture = screen_editing().capture;
        let surface = physical_surface(physical_frame(1, 10, 11, 931, 522));
        let bounds = Rectangle::with_size(Size::new(800.0, 500.0));
        let region = capture.committed.clone();
        let drafts = [Draft::Resolved(region.clone())];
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
                drafts: &drafts,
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
            drafts: &drafts,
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
            drafts: &[Draft::Resolved(capture.committed.clone())],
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
