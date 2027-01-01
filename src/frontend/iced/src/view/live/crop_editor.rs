use super::Message;
use super::slots::{SlotChoice, Slots};
use crate::fluent_theme::{Element, Theme};
use crate::generated::{
    LiveCaptureFacts, LiveCaptureMode, LiveCrop, LiveCropPlacement, LiveCropRoute,
    LiveGeometryIdentity, VisualExtent, VisualRegion, constraint_livecroprouteclasses,
    default_livecroproute,
};
use crate::presentation_surface::{
    self, Surface,
    geometry::{HANDLES, Handle, MOVE},
};
use iced::advanced::{Layout, Renderer as _, Shell, Widget, layout, mouse, renderer, widget};
use iced::{Border, Color, Event, Fill, Length, Rectangle, Size};

/// Stable resize targets ordered clockwise from the northwest corner.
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
/// Identifies the capture preview supporting crop interaction.
pub(crate) const PREVIEW_ID: &str = "live.crop.preview";
/// Lazily initialized native routing choice for crops without explicit routes.
static DEFAULT_ROUTE: std::sync::LazyLock<LiveCropRoute> =
    std::sync::LazyLock::new(|| default_livecroproute().expect("native crop route default"));

/// Change how a single crop selects models and classes.
#[derive(Debug, Clone)]
pub enum RouteEdit {
    /// Assign the crop to an occupied model slot.
    Slot(
        /// Native slot number used for inference.
        u32,
    ),
    /// Clear explicit names to include every class.
    All,
    /// Add or remove one named class.
    Toggle(
        /// Exact catalog spelling used for membership comparison.
        String,
    ),
    /// Edit the proposed additional class name.
    Name(
        /// Untrimmed text pending explicit insertion.
        String,
    ),
    /// Append a distinct trimmed class name within native limits.
    Add,
}

/// Interaction scoped to the displayed capture geometry.
#[derive(Debug, Clone)]
pub enum Edit {
    /// Edit the horizontal extent of the selected crop.
    Width(
        /// Proposed width in source pixels.
        String,
    ),
    /// Edit the vertical extent of the selected crop.
    Height(
        /// Proposed height in source pixels.
        String,
    ),
    /// Adjust placement relative to horizontal centering.
    X(
        /// Signed pixel offset from the centered left edge.
        String,
    ),
    /// Adjust placement relative to vertical centering.
    Y(
        /// Signed pixel offset from the centered top edge.
        String,
    ),
    /// Change which crop receives subsequent edits.
    Select(
        /// Zero-based position in the current draft list.
        usize,
    ),
    /// Modify routing only if the originating crop remains selected.
    Route(
        /// Draft index captured by the routing panel.
        usize,
        /// Model or class change applied to that draft.
        RouteEdit,
    ),
    /// Duplicate an admitted placement or start from the capture default.
    Add,
    /// Remove the current draft and clamp the remaining selection.
    Remove,
    /// Update a resolved placement during pointer movement.
    Drag(
        /// Replacement rectangle expressed in source pixels.
        VisualRegion,
    ),
    /// Move the selected crop to the middle of the source.
    Center,
    /// Restore default placements or retained refused geometry.
    Reset,
    /// Submit all placements when the combined layout is valid.
    Apply,
}

/// Preserves editable placement data even when source coordinates cannot resolve.
enum Draft {
    /// A source-relative rectangle with its model routing.
    Resolved(
        /// Absolute crop bounds in source pixels.
        VisualRegion,
        /// Model and class assignment retained across geometry edits.
        LiveCropRoute,
    ),
    /// Keep an invalid placement available for correction.
    Unresolved(
        /// Original size, centered offsets and route rejected by geometry resolution.
        LiveCropPlacement,
    ),
}

impl Draft {
    /// Convert centered offsets to source coordinates or retain the original placement.
    fn resolve(placement: LiveCropPlacement, source: &VisualExtent) -> Self {
        let width = placement.extent.width;
        let height = placement.extent.height;
        match (
            position(placement.x, width, source.width),
            position(placement.y, height, source.height),
        ) {
            (Some(x), Some(y)) => Self::Resolved(
                VisualRegion {
                    x,
                    y,
                    width,
                    height,
                },
                placement.route,
            ),
            _ => Self::Unresolved(placement),
        }
    }

    /// Borrow absolute bounds only for a resolved draft.
    fn region(&self) -> Option<&VisualRegion> {
        match self {
            Self::Resolved(region, _) => Some(region),
            Self::Unresolved(_) => None,
        }
    }

    /// Borrow model routing regardless of placement validity.
    fn route(&self) -> &LiveCropRoute {
        match self {
            Self::Resolved(_, route) => route,
            Self::Unresolved(placement) => &placement.route,
        }
    }

    /// Edit a draft’s route without requiring valid geometry.
    fn route_mut(&mut self) -> &mut LiveCropRoute {
        match self {
            Self::Resolved(_, route) => route,
            Self::Unresolved(placement) => &mut placement.route,
        }
    }

    /// Borrow resolved geometry only when it satisfies current capture limits.
    fn admitted(&self, capture: &LiveCaptureFacts) -> Option<&VisualRegion> {
        self.region().filter(|region| admitted(region, capture))
    }
}

/// Owns editable placement, routing and text for one capture identity.
pub(super) struct Editor {
    /// Session and geometry generation required by incoming edits.
    identity: LiveGeometryIdentity,
    /// Slot membership version sent with a complete crop submission.
    live_membership_version: u64,
    /// Capture phase used to determine whether drafts remain reusable.
    mode: LiveCaptureMode,
    /// Ordered placements including any unresolved refusals.
    drafts: Vec<Draft>,
    /// Zero-based crop position targeted by the controls.
    selected: usize,
    /// Pending custom class name for the current route.
    class_name: String,
    /// Horizontal extent text in source pixels.
    width: String,
    /// Vertical extent text in source pixels.
    height: String,
    /// Horizontal centering offset text in signed pixels.
    x: String,
    /// Vertical centering offset text in signed pixels.
    y: String,
}

/// Check for positive overlapping area, excluding contact along an edge.
fn intersects(a: &VisualRegion, b: &VisualRegion) -> bool {
    a.x < b.x.saturating_add(b.width)
        && b.x < a.x.saturating_add(a.width)
        && a.y < b.y.saturating_add(b.height)
        && b.y < a.y.saturating_add(a.height)
}

impl Editor {
    /// Borrow one route per draft in placement order.
    pub(super) fn routes(&self) -> impl ExactSizeIterator<Item = &LiveCropRoute> {
        self.drafts.iter().map(Draft::route)
    }

    /// Retain compatible drafts and clear or rebuild on missing or changed capture facts.
    pub(super) fn sync(
        editor: &mut Option<Self>,
        capture: Option<&LiveCaptureFacts>,
        live_membership_version: u64,
    ) {
        let Some(capture) = capture.filter(|facts| {
            facts.identity.session != 0
                && facts.sourceextent.width > 0
                && facts.sourceextent.height > 0
        }) else {
            *editor = None;
            return;
        };
        let retained = editor.as_ref().filter(|editor| {
            editor.identity == capture.identity
                && editor.live_membership_version == live_membership_version
        });
        let regions = if capture.fullsource {
            &[][..]
        } else {
            capture.regions.as_slice()
        };
        if retained.is_some_and(|editor| {
            editor.mode == capture.mode
                && (capture.mode == LiveCaptureMode::Editing
                    || (editor.drafts.len() == regions.len()
                        && editor.drafts.iter().enumerate().all(|(index, draft)| {
                            draft.region() == regions.get(index)
                                && draft.route()
                                    == capture.routes.get(index).unwrap_or(&DEFAULT_ROUTE)
                        })))
        }) {
            return;
        }
        let mut draft = Self {
            identity: capture.identity.clone(),
            live_membership_version,
            mode: capture.mode,
            drafts: Vec::new(),
            selected: retained.map_or(0, |editor| editor.selected),
            class_name: String::new(),
            width: String::new(),
            height: String::new(),
            x: String::new(),
            y: String::new(),
        };
        draft.restore(capture, regions, &capture.routes);
        draft.refresh_fields(capture);
        *editor = Some(draft);
    }

    /// Recover rejected placements when present or pair supplied regions with their routes.
    fn restore(
        &mut self,
        capture: &LiveCaptureFacts,
        regions: &[VisualRegion],
        routes: &[LiveCropRoute],
    ) {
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
                .extend(regions.iter().enumerate().map(|(index, region)| {
                    Draft::Resolved(
                        region.clone(),
                        routes.get(index).unwrap_or(&DEFAULT_ROUTE).clone(),
                    )
                }));
        }
        self.selected = self.selected.min(self.drafts.len().saturating_sub(1));
    }

    /// Display selected dimensions and centered offsets or clear fields without a selection.
    fn refresh_fields(&mut self, capture: &LiveCaptureFacts) {
        let Some(draft) = self.drafts.get(self.selected) else {
            self.width.clear();
            self.height.clear();
            self.x.clear();
            self.y.clear();
            return;
        };
        let (width, height, x, y) = match draft {
            Draft::Resolved(region, _) => (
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

    /// Check identity, fields, layout limits and same-slot overlap, accepting no crops only if the
    /// whole source fits.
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
                .filter(|other| other.route().slot == draft.route().slot)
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

    /// Accept matching editing geometry and return a complete crop only for valid application.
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
        let clear_name = matches!(
            edit,
            Edit::Select(_) | Edit::Add | Edit::Remove | Edit::Reset
        );
        match (edit, self.drafts.get_mut(self.selected)) {
            (Edit::Route(index, change), Some(draft)) if index == self.selected => {
                let route = draft.route_mut();
                match change {
                    RouteEdit::Slot(slot) => {
                        route.slot = slot;
                        self.class_name.clear();
                    }
                    RouteEdit::Name(name) => self.class_name = name,
                    RouteEdit::All => {
                        route.classes.clear();
                        self.class_name.clear();
                    }
                    RouteEdit::Toggle(name) => {
                        if let Some(i) = route.classes.iter().position(|c| *c == name) {
                            route.classes.remove(i);
                        } else if can_add_class(route, &name) {
                            route.classes.push(name);
                        }
                    }
                    RouteEdit::Add => {
                        let name = self.class_name.trim();
                        if can_add_class(route, name) {
                            route.classes.push(name.to_owned());
                            self.class_name.clear();
                        }
                    }
                }
                return None;
            }
            (Edit::Select(index), _) if index < count => self.selected = index,
            (Edit::Add, current) if count < capture.maximumregions as usize => {
                let (new, route) = match current {
                    Some(draft) => (draft.region()?, draft.route()),
                    None => (&capture.defaultcrop, &*DEFAULT_ROUTE),
                };
                if !admitted(new, capture) {
                    return None;
                }
                let new = Draft::Resolved(new.clone(), route.clone());
                self.drafts.push(new);
                self.selected = count;
            }
            (Edit::Remove, Some(_)) => {
                self.drafts.remove(self.selected);
                self.selected = self.selected.min(self.drafts.len().saturating_sub(1));
            }
            (Edit::Reset, _) => {
                self.selected = 0;
                self.restore(capture, &capture.defaultregions, &capture.defaultroutes);
            }
            (Edit::Drag(replacement), Some(Draft::Resolved(region, _)))
                if admitted(&replacement, capture) =>
            {
                *region = replacement;
            }
            (Edit::Center, Some(Draft::Resolved(region, _))) => {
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
                    livemembershipversion: self.live_membership_version,
                    regions,
                    routes: if self.routes().all(|r| r == &*DEFAULT_ROUTE) {
                        Vec::new()
                    } else {
                        self.routes().cloned().collect()
                    },
                });
            }
            (change, Some(draft)) => {
                match change {
                    Edit::X(value) => {
                        self.x = value;
                        if let Draft::Resolved(region, _) = draft
                            && let Some(x) =
                                position(self.x.parse().ok()?, region.width, source.width)
                        {
                            region.x = x;
                        }
                    }
                    Edit::Y(value) => {
                        self.y = value;
                        if let Draft::Resolved(region, _) = draft
                            && let Some(y) =
                                position(self.y.parse().ok()?, region.height, source.height)
                        {
                            region.y = y;
                        }
                    }
                    Edit::Width(value) => {
                        self.width = value;
                        if let Draft::Resolved(region, _) = draft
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
                        if let Draft::Resolved(region, _) = draft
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
                        route: draft.route().clone(),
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
        if clear_name {
            self.class_name.clear();
        }
        self.refresh_fields(capture);
        None
    }

    /// Build an interactive overlay or empty space when no placement is admissible.
    pub(super) fn overlay<'a>(
        &'a self,
        capture: &'a LiveCaptureFacts,
        surface: Surface,
        enabled: bool,
        choices: Vec<SlotChoice>,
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
            choices,
            capture,
            surface,
            enabled,
        })
    }
}

/// Require a distinct nonempty name within byte and class-count bounds.
fn can_add_class(route: &LiveCropRoute, name: &str) -> bool {
    let limit = constraint_livecroprouteclasses();
    !name.is_empty()
        && name.len() <= limit.maximum_bytes
        && route.classes.len() < limit.maximum_items as usize
        && !route.classes.iter().any(|existing| existing == name)
}

/// One class choice from the draft or model catalog.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct RouteClass {
    /// Class spelling preserved even as model preparation changes the catalog.
    pub(crate) name: String,
    /// This name already belongs to the explicit inclusion list.
    pub(crate) active: bool,
}

/// Selection and admission facts for one crop’s model route.
pub(crate) struct CropRouting<'a> {
    /// Session, generation, crop position and slot identifying these controls.
    pub(crate) identity: (u64, u64, usize, u32),
    /// Zero-based position of the crop receiving route changes.
    pub(crate) index: usize,
    /// Matching slot choice when the assigned model is available.
    pub(crate) model: Option<SlotChoice>,
    /// Pending class text borrowed from the editor.
    pub(crate) name: &'a str,
    /// Matching editable preview and settings permit routing changes.
    pub(crate) editable: bool,
    /// No class names restrict the assigned model.
    pub(crate) all: bool,
    /// The trimmed draft can be inserted into this editable route.
    pub(crate) add: bool,
    /// At least one authored or catalog class can be shown.
    pub(crate) has_classes: bool,
    /// Optional class selection for the routing chooser.
    pub(crate) choice: Option<RouteClass>,
    /// Comma-separated names explicitly included in this route.
    pub(crate) included: String,
}

impl crate::studio::Page for CropRouting<'_> {
    /// Bind crop routing controls to the Live feature.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Live;
}

impl Editor {
    /// Keep authored names editable while the model catalog changes and add matching slot classes.
    pub(super) fn routing<'a>(
        &'a self,
        model: &crate::view_model::ApplicationModel,
        slots: &Slots<'_>,
    ) -> Option<Element<'a, Message>> {
        use crate::studio::crop_routing::{self, Action};
        let route = self.drafts.get(self.selected)?.route();
        let editable = model.live_crop_available(LiveCaptureMode::Editing)
            && model.live_preview_matches()
            && model.settings_edit_available();
        let mut classes: Vec<_> = route
            .classes
            .iter()
            .map(|name| RouteClass {
                name: name.clone(),
                active: true,
            })
            .collect();
        // A newly selected model can still be preparing. Keep every authored
        // name editable while its catalog is unavailable or changing.
        for row in &model.live_catalog_rows {
            if row.slotmask & (1 << route.slot) != 0
                && let Some(key) = &row.key
                && !route.classes.contains(&key.name.value)
            {
                classes.push(RouteClass {
                    name: key.name.value.clone(),
                    active: false,
                });
            }
        }
        let models = slots.choices();
        let shown = CropRouting {
            identity: (
                self.identity.session,
                self.identity.generation,
                self.selected,
                route.slot,
            ),
            index: self.selected,
            model: models.iter().find(|s| s.slot == route.slot).cloned(),
            name: &self.class_name,
            editable,
            all: route.classes.is_empty(),
            add: editable && can_add_class(route, self.class_name.trim()),
            has_classes: !classes.is_empty(),
            choice: None,
            included: route.classes.join(", "),
        };
        let index = self.selected;
        Some(
            crop_routing::view(&crop_routing::State::default(), &shown, models, classes).map(
                move |action| {
                    let change = match action {
                        Action::RouteSlot(choice) => RouteEdit::Slot(choice.slot),
                        Action::RouteEdit(change) => change,
                        Action::RouteToggle(class) => RouteEdit::Toggle(class.name),
                    };
                    Message::Crop(self.identity.clone(), Edit::Route(index, change))
                },
            ),
        )
    }
}

/// Selectable crop position or command to cancel editing.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct CropChoice {
    /// Zero-based draft index, absent for cancellation.
    pub(crate) index: Option<usize>,
}

impl CropChoice {
    /// Construct a chooser item targeting an existing draft.
    fn new(index: usize) -> Self {
        Self { index: Some(index) }
    }
}

/// Layout and action availability for the crop control strip.
pub(crate) struct CropStrip<'a> {
    /// Running capture’s session and geometry generation when available.
    pub(crate) identity: Option<(u64, u64)>,
    /// Chooser entry corresponding to the active placement.
    pub(crate) selected: Option<CropChoice>,
    /// Editable text for the selected draft when present.
    pub(crate) fields: Option<CropFields<'a>>,
    /// Show the selector when editing or cancellation is possible.
    pub(crate) chooser: bool,
    /// A matching preview admits changes to the current layout.
    pub(crate) editable: bool,
    /// The matching editor is in capture editing mode.
    pub(crate) editing: bool,
    /// Capture is currently processing frames.
    pub(crate) processing: bool,
    /// The complete draft passes geometry and field checks.
    pub(crate) valid: bool,
    /// Room remains for another crop in the editable layout.
    pub(crate) add: bool,
    /// An existing draft can be deleted.
    pub(crate) remove: bool,
    /// Native state permits restoring previous placements.
    pub(crate) undo: bool,
    /// Processing can switch into crop editing.
    pub(crate) begin: bool,
    /// Control height in logical pixels, at least 42.
    pub(crate) height: f32,
    /// Chooser width in logical pixels, at least 122.
    pub(crate) selector_width: f32,
    /// Numeric field width in logical pixels, at least 48.
    pub(crate) field_width: f32,
}

/// Borrowed display strings for the selected crop.
pub(crate) struct CropFields<'a> {
    /// Current width text measured in source pixels.
    pub(crate) width: &'a str,
    /// Current height text measured in source pixels.
    pub(crate) height: &'a str,
    /// Current signed horizontal offset from center.
    pub(crate) x: &'a str,
    /// Current signed vertical offset from center.
    pub(crate) y: &'a str,
}

impl crate::studio::Page for CropStrip<'_> {
    /// Associate placement controls with the Live workflow.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Live;
}

/// Render crop actions using only an editor matching the current geometry identity.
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

/// Convert a valid position into a signed offset from integer centering.
fn offset(position: u32, size: u32, source: u32) -> i64 {
    position as i64 - ((source - size) / 2) as i64
}
/// Resolve a signed offset, rejecting zero size or out-of-source placement.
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

/// Require valid source bounds and dimensions within the capture limit.
fn admitted(region: &VisualRegion, capture: &LiveCaptureFacts) -> bool {
    region.width <= capture.maximumcrop.width
        && region.height <= capture.maximumcrop.height
        && presentation_surface::metadata::valid_region(region, &capture.sourceextent)
}

/// Parse a positive pixel count within both source and crop maxima.
fn dimension(text: &str, maximum: u32, extent: u32) -> Option<u32> {
    text.parse()
        .ok()
        .filter(|value| (1..=maximum.min(extent)).contains(value))
}

/// Retains the initial pointer and rectangle throughout a resize or move.
pub(super) struct Drag {
    /// Capture generation whose replacement invalidates the gesture.
    identity: LiveGeometryIdentity,
    /// Selected resize edge, corner or whole-rectangle movement.
    handle: Handle,
    /// Starting pointer coordinates in source space.
    origin: (f32, f32),
    /// Original source rectangle before applying pointer deltas.
    region: VisualRegion,
}

impl Drag {
    /// Capture an immutable drag baseline for the supplied geometry.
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
    /// Compute a replacement within current source and crop limits.
    fn region_at(&self, point: (f32, f32), facts: &LiveCaptureFacts) -> VisualRegion {
        self.bounded_region(point, &facts.sourceextent, &facts.maximumcrop)
    }
    /// Round source-space motion to pixels and clamp the transformed rectangle.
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

/// Interactive crop rectangles drawn over a fitted capture image.
struct Overlay<'a> {
    /// Placement drafts borrowed for hit testing and rendering.
    drafts: &'a [Draft],
    /// Model slots used to color and label the regions.
    choices: Vec<SlotChoice>,
    /// Draft index whose resize handles should appear.
    selected: usize,
    /// Current source geometry and placement restrictions.
    capture: &'a LiveCaptureFacts,
    /// Displayed image supplying fitted screen bounds.
    surface: Surface,
    /// Allow pointer selection and manipulation of crop geometry.
    enabled: bool,
}

/// Assign a consistent display color by model slot.
fn slot_color(slot: u32) -> Color {
    match slot {
        0 => Color::from_rgb8(68, 197, 255),
        1 => Color::from_rgb8(255, 184, 71),
        2 => Color::from_rgb8(118, 233, 159),
        _ => Color::from_rgb8(239, 135, 230),
    }
}

/// Retained pointer gesture and cached labels for the overlay widget.
struct OverlayState {
    /// Active resize or movement baseline until release or invalidation.
    drag: Option<Drag>,
    /// Slot choices against which label caches were constructed.
    choices: Vec<SlotChoice>,
    /// Reusable rendered text indexed by slot choice position.
    labels: Vec<presentation_surface::labels::CachedLabel>,
}

impl Overlay<'_> {
    /// Borrow the selected rectangle only when valid for this capture.
    fn selected_region(&self) -> Option<&VisualRegion> {
        self.drafts.get(self.selected)?.admitted(self.capture)
    }

    /// Scale source pixel coordinates into the fitted display rectangle.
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

    /// Return fitted image and selected crop bounds when both exist.
    fn rectangles(&self, bounds: Rectangle) -> Option<(Rectangle, Rectangle)> {
        let image = self.surface.fitted_bounds(bounds)?;
        Some((image, self.project(image, self.selected_region()?)))
    }

    /// Prefer selected resize handles, then the smallest containing crop with selection breaking
    /// ties.
    fn hit(&self, image: Rectangle, point: iced::Point) -> Option<(usize, Handle)> {
        let handle = self
            .selected_region()
            .and_then(|region| Handle::hit(self.project(image, region), point));
        if let Some(handle) = handle.filter(|h| *h != MOVE) {
            return Some((self.selected, handle));
        }
        if !image.contains(point) {
            return None;
        }
        self.drafts
            .iter()
            .enumerate()
            .filter_map(|(index, draft)| {
                let region = draft.admitted(self.capture)?;
                self.project(image, region)
                    .contains(point)
                    .then_some((index, u64::from(region.width) * u64::from(region.height)))
            })
            .min_by_key(|&(index, area)| (area, index != self.selected))
            .map(|(index, _)| (index, MOVE))
    }

    /// Start or update bounded drags and cancel stale gestures on lost input or geometry.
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
                if let Some(point) = cursor.position()
                    && let Some((index, handle)) = self.hit(image, point)
                {
                    if index != self.selected {
                        shell.publish(Message::Crop(
                            self.capture.identity.clone(),
                            Edit::Select(index),
                        ));
                    } else if let Some(region) = selected {
                        *drag = Some(Drag {
                            identity: self.capture.identity.clone(),
                            handle,
                            origin: presentation_surface::source_boundary(image, point, extent),
                            region: region.clone(),
                        });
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
    /// Identify the retained crop interaction state in Iced’s widget tree.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<OverlayState>()
    }
    /// Initialize slot label caches with no active drag.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(OverlayState {
            drag: None,
            choices: self.choices.clone(),
            labels: self
                .choices
                .iter()
                .map(|choice| {
                    presentation_surface::labels::CachedLabel::new(
                        format!("{} · {}", choice.slot, choice.name),
                        slot_color(choice.slot),
                    )
                })
                .collect(),
        })
    }
    /// Rebuild the cached state when model choices change.
    fn diff(&mut self, tree: &mut widget::Tree) {
        if tree.state.downcast_ref::<OverlayState>().choices != self.choices {
            tree.state = self.state();
        }
    }
    /// Request the full area allocated to the crop overlay.
    fn size(&self) -> Size<Length> {
        Size::new(Fill, Fill)
    }
    /// Fill available layout limits as a single overlay node.
    fn layout(
        &mut self,
        _: &mut widget::Tree,
        _: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        layout::atomic(limits, Fill, Fill)
    }

    /// Expose image, routed crop, selection and handle bounds to widget operations.
    fn operate(
        &mut self,
        _: &mut widget::Tree,
        layout: Layout<'_>,
        _: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        if let Some((image, crop)) = self.rectangles(layout.bounds()) {
            operation.container(Some(&widget::Id::from("live.crop.image")), image);
            for (index, draft) in self.drafts.iter().enumerate() {
                if let Some(region) = draft.admitted(self.capture) {
                    let id = format!("live.crop.overlay.{index}.slot.{}", draft.route().slot);
                    operation.container(Some(&widget::Id::from(id)), self.project(image, region));
                }
            }
            operation.container(Some(&widget::Id::from("live.crop.rectangle")), crop);
            for (handle, id) in HANDLES.into_iter().zip(HANDLE_IDS) {
                operation.container(Some(&widget::Id::from(id)), handle.bounds(crop));
            }
        }
    }

    // CLEANUP-OFF: Iced Widget requires this exact update signature for each independent widget.
    /// Reduce pointer events against current layout and retained drag state.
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
            &mut tree.state.downcast_mut::<OverlayState>().drag,
            event,
            layout.bounds(),
            cursor,
            *viewport,
            shell,
        );
    }

    /// Choose resize, move or selection cursors only for enabled interaction.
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
        if let Some(drag) = &tree.state.downcast_ref::<OverlayState>().drag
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
        self.surface
            .fitted_bounds(layout.bounds())
            .and_then(|image| self.hit(image, cursor.position()?))
            .map_or_else(mouse::Interaction::default, |(index, handle)| {
                if index == self.selected {
                    handle.interaction()
                } else {
                    mouse::Interaction::Pointer
                }
            })
    }

    /// Clip labels and handles to the viewport and shade outside a lone selected crop.
    fn draw(
        &self,
        tree: &widget::Tree,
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
            let state = tree.state.downcast_ref::<OverlayState>();
            for (index, draft) in self.drafts.iter().enumerate() {
                let Some(region) = draft.admitted(self.capture) else {
                    continue;
                };
                let slot = draft.route().slot;
                let color = slot_color(slot);
                let bounds = self.project(image, region);
                if let Some(i) = self.choices.iter().position(|choice| choice.slot == slot)
                    && let Some(area) = image.intersection(&clip)
                {
                    state.labels[i].draw_above(renderer, bounds, area);
                }
                if index == self.selected {
                    continue;
                }
                renderer.fill_quad(
                    renderer::Quad {
                        bounds,
                        border: Border {
                            width: 2.0,
                            color,
                            ..Default::default()
                        },
                        ..Default::default()
                    },
                    Color { a: 0.08, ..color },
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
                        color: slot_color(self.drafts[self.selected].route().slot),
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
    fn nested_crops_admit_different_slots_and_keep_class_edits_with_their_crop() {
        let mut capture = screen_editing().capture;
        capture.maximumregions = 16;
        capture.sourceextent = VisualExtent {
            width: 1920,
            height: 1080,
        };
        capture.maximumcrop = capture.sourceextent.clone();
        capture.regions.clear();
        let mut draft = None;
        let placements = [(-495, 640, 0), (0, 350, 1), (495, 640, 0), (0, 100, 2)];
        for (x, size, slot) in placements {
            let region = VisualRegion {
                x: position(x, size, 1920).unwrap(),
                y: position(0, size, 1080).unwrap(),
                width: size,
                height: size,
            };
            capture.regions.push(region);
            capture.routes.push(LiveCropRoute {
                slot,
                classes: if slot == 0 {
                    vec!["person".into()]
                } else {
                    vec![]
                },
            });
        }
        capture.defaultregions = capture.regions.clone();
        capture.defaultroutes = capture.routes.clone();
        Editor::sync(&mut draft, Some(&capture), 17);
        let editor = draft.as_mut().unwrap();
        let edit = |editor: &mut Editor, action| editor.edit(&capture.identity, action, &capture);
        edit(editor, Edit::Select(1));
        let image = Rectangle::with_size(Size::new(960., 540.));
        let overlay = Overlay {
            drafts: &editor.drafts,
            choices: vec![],
            selected: editor.selected,
            capture: &capture,
            surface: physical_surface(physical_frame(1, 10, 11, 1920, 1080)),
            enabled: true,
        };
        assert_eq!(overlay.hit(image, image.center()), Some((3, MOVE)));
        assert_eq!(overlay.hit(image, Point::new(430., 270.)), Some((1, MOVE)));
        assert_eq!(edit(editor, Edit::Apply).unwrap().routes, capture.routes);
        edit(editor, Edit::Select(3));
        edit(editor, Edit::Route(3, RouteEdit::Slot(1)));
        assert!(edit(editor, Edit::Apply).is_none());
        edit(editor, Edit::Route(3, RouteEdit::Slot(2)));
        edit(
            editor,
            Edit::Route(3, RouteEdit::Name("traffic light".into())),
        );
        edit(editor, Edit::Route(3, RouteEdit::Add));
        edit(editor, Edit::Route(3, RouteEdit::Toggle("person".into())));
        edit(editor, Edit::Route(1, RouteEdit::All));
        let request = edit(editor, Edit::Apply).unwrap();
        assert_eq!(request.livemembershipversion, 17);
        assert_eq!(request.routes[3].classes, ["traffic light", "person"]);
        assert_eq!(&request.routes[..3], &capture.routes[..3]);
        edit(editor, Edit::Remove);
        assert_eq!(
            edit(editor, Edit::Apply).unwrap().routes,
            capture.routes[..3]
        );
        edit(editor, Edit::Reset);
        let reset = edit(editor, Edit::Apply).unwrap();
        assert_eq!(reset.routes, capture.defaultroutes);
        assert_eq!(reset.regions, capture.defaultregions);
        edit(editor, Edit::Remove);
        Editor::sync(&mut draft, Some(&capture), 18);
        let refreshed = edit(draft.as_mut().unwrap(), Edit::Apply).unwrap();
        assert_eq!(refreshed.livemembershipversion, 18);
        assert_eq!(refreshed.routes, capture.routes);
        capture.mode = LiveCaptureMode::Processing;
        Editor::sync(&mut draft, Some(&capture), 18);
        capture.routes[0].classes.clear();
        Editor::sync(&mut draft, Some(&capture), 18);
        assert_eq!(draft.unwrap().drafts[0].route(), &capture.routes[0]);
    }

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
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
        let editor = draft.as_mut().unwrap();
        let singleton = editor
            .edit(&capture.identity, Edit::Apply, &capture)
            .unwrap();
        assert_eq!(singleton.regions, capture.regions);
        editor.edit(&capture.identity, Edit::Remove, &capture);
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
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
            route: DEFAULT_ROUTE.clone(),
            x: i32::MIN,
            y: 29,
            extent: VisualExtent {
                width: u32::MAX,
                height: 500,
            },
        }];
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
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
            route: DEFAULT_ROUTE.clone(),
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
        Editor::sync(&mut draft, Some(&capture), 0);
        let editor = draft.as_mut().unwrap();
        assert_eq!(editor.x, i32::MIN.to_string());
        edit(editor, Edit::X("-10".into()));
        edit(editor, Edit::Select(2));
        assert_eq!(editor.x, i32::MAX.to_string());
        assert_eq!(editor.width, "0");
        edit(editor, Edit::X("-".into()));
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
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
        Editor::sync(&mut draft, Some(&capture), 0);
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
            Editor::sync(&mut draft, Some(&capture), 0);
            let editor = draft.as_mut().unwrap();
            assert_eq!(editor.drafts.len(), 1);
            assert_eq!(editor.drafts[0].region(), Some(&capture.committed));
            assert!(editor.edit(&old, Edit::Apply, &capture).is_none());
            editor.edit(&capture.identity, Edit::Reset, &capture);
        }
        Editor::sync(&mut draft, None, 0);
        assert!(draft.is_none());
    }

    #[test]
    fn crop_body_selection_stops_at_the_fitted_image_edges() {
        let mut capture = screen_editing().capture;
        capture.sourceextent.width = 100;
        capture.sourceextent.height = 100;
        let drafts = [
            Draft::Unresolved(LiveCropPlacement {
                route: DEFAULT_ROUTE.clone(),
                x: i32::MAX,
                y: 0,
                extent: capture.sourceextent.clone(),
            }),
            Draft::Resolved(
                VisualRegion {
                    x: 0,
                    y: 0,
                    width: 20,
                    height: 20,
                },
                DEFAULT_ROUTE.clone(),
            ),
            Draft::Resolved(
                VisualRegion {
                    x: 70,
                    y: 70,
                    width: 10,
                    height: 10,
                },
                DEFAULT_ROUTE.clone(),
            ),
        ];
        let mut overlay = Overlay {
            drafts: &drafts,
            choices: vec![],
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
            let mut shell = crate::test_support::widgets::shell(&mut messages);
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
                    &mut crate::test_support::widgets::shell(&mut messages),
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
        let drafts = [Draft::Resolved(region.clone(), DEFAULT_ROUTE.clone())];
        let mut drag = None;
        let send = |overlay: &Overlay<'_>, drag: &mut Option<Drag>, event: Event, point: Point| {
            let mut messages = Vec::new();
            overlay.input(
                drag,
                &event,
                bounds,
                mouse::Cursor::Available(point),
                bounds,
                &mut crate::test_support::widgets::shell(&mut messages),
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
                choices: vec![],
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
            choices: vec![],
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
            drafts: &[Draft::Resolved(
                capture.committed.clone(),
                DEFAULT_ROUTE.clone(),
            )],
            choices: vec![],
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
