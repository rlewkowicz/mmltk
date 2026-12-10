use super::{
    Command, Message,
    classes::{Edit, Mutation},
    regions,
};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{
    image_assist::{self, ClickTool, bounds, choice, scalar},
    status_text,
};
use crate::view_model::{ApplicationModel, LiveDraw};
use iced::widget::{checkbox, column, container, keyed_column, row, text, text_input};

#[derive(Debug, Clone)]
pub enum Action {
    Add,
    AddFor(LiveClassKey),
    Select(u32),
    Close,
    Delete,
    Move(i8),
    Reset,
    Enabled(bool),
    Visible(bool),
    Name(String),
    DetectionDomain(bool),
    CreateMask(bool),
    MaskOperation(AssistMaskOperation),
    TouchingMaskOnly(bool),
    Target(Option<LiveClassKey>),
    Domain(Option<(LiveSpatialBinding, VisualRegion)>),
    Outside(bool),
    AllowCutoff(bool),
    ChooseRegion,
    Editor(image_assist::Message),
    Preview(LiveAssistView),
    Apply,
    Cancel,
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Slider {
    Field(u32, image_assist::Slider),
}

impl Action {
    pub(super) fn reserves_policy(&self, owner: Option<u32>, policy: &LiveDetectionPolicy) -> bool {
        use image_assist::{Change, Message as Input};
        match self {
            Self::Add | Self::AddFor(_) | Self::Apply | Self::Cancel => true,
            Self::Delete
            | Self::Move(_)
            | Self::Reset
            | Self::Enabled(_)
            | Self::Name(_)
            | Self::DetectionDomain(_)
            | Self::CreateMask(_)
            | Self::MaskOperation(_)
            | Self::TouchingMaskOnly(_)
            | Self::Target(_)
            | Self::Domain(_)
            | Self::Outside(_)
            | Self::AllowCutoff(_)
            | Self::Editor(
                Input::Undo | Input::Redo | Input::Edit(Change::Recipe(_) | Change::Invert(_)),
            ) => owner.is_some_and(|id| policy.layers.iter().any(|layer| layer.id.value == id)),
            Self::Select(_)
            | Self::Close
            | Self::Visible(_)
            | Self::ChooseRegion
            | Self::Preview(_)
            | Self::Editor(Input::ClickTool(_) | Input::Finish | Input::Edit(Change::Opacity(_))) => {
                false
            }
            Self::Editor(Input::AdvancedColor(_)) => false,
        }
    }
    pub(super) fn slider(&self, owner: Option<u32>) -> Option<Slider> {
        match self {
            Self::Editor(image_assist::Message::Edit(change)) => {
                Some(Slider::Field(owner?, change.slider()?))
            }
            _ => None,
        }
    }
}
#[derive(Default)]
pub(super) struct Editor {
    advanced_color: bool,
    layer: Option<u32>,
    tool: ClickTool,
    pressed: bool,
    choosing_region: bool,
    brush_point: Option<(u32, u32)>,
    history: std::collections::BTreeMap<u32, LiveAssistLayer>,
    held: Option<u64>,
    binding: Option<LiveSpatialBinding>,
    preview: Option<LiveAssistPreview>,
    sent_preview: Option<LiveAssistPreview>,
    refused_preview: bool,
    preview_generation: u64,
    preview_debounce: bool,
}
pub(super) enum ClickResult {
    Command(Command),
    Domain(u32, LiveSpatialBinding, VisualRegion),
}
pub(super) enum Result {
    Edit(Edit),
    Preview,
    PreviewDebounced(u64),
}

fn layer_edit(
    op: LiveListOperation,
    index: usize,
    destination: usize,
    value: Option<LiveAssistLayer>,
) -> Edit {
    Edit::Mutation(
        Mutation::LiveLayerEdit(LiveLayerEdit {
            operation: op,
            index: index as u16,
            destination: destination as u16,
            value,
        }),
        LiveEditDelivery::Preview,
    )
}

impl Editor {
    pub(super) fn reset(&mut self) {
        *self = Self {
            preview_generation: self.preview_generation,
            ..Self::default()
        };
    }
    fn select_layer(&mut self, model: &ApplicationModel, id: u32) -> bool {
        self.layer = Some(id);
        self.tool = ClickTool::Navigate;
        self.choosing_region = false;
        self.end_pointer();
        let Some(state) = model.live_snapshot.as_ref() else {
            return false;
        };
        let mut preview = self
            .preview
            .clone()
            .unwrap_or_else(|| state.view.preview.clone());
        if preview.view == LiveAssistView::Off || preview.view == LiveAssistView::Combined {
            return false;
        }
        preview.layer.value = id;
        self.preview = Some(preview);
        self.refused_preview = false;
        true
    }
    fn close(&mut self) {
        self.layer = None;
        self.tool = ClickTool::Navigate;
        self.choosing_region = false;
        self.advanced_color = false;
        self.end_pointer();
    }
    pub(super) fn reconcile(&mut self, policy: &LiveDetectionPolicy) {
        if let Some(id) = self.layer
            && self.selected(policy).is_none()
        {
            self.close();
            self.history.remove(&id);
        }
    }
    fn selected<'a>(&self, p: &'a LiveDetectionPolicy) -> Option<(usize, &'a LiveAssistLayer)> {
        p.layers
            .iter()
            .enumerate()
            .find(|(_, l)| Some(l.id.value) == self.layer)
    }
    pub(super) fn disconnect(&mut self) {
        self.preview_debounce = false;
        self.sent_preview = None;
        self.refused_preview = self.preview.is_some();
        self.history.clear();
        self.pressed = false;
    }
    pub(super) fn next_preview(&mut self, model: &ApplicationModel) -> Option<LivePreviewRequest> {
        if self.preview_debounce
            || self.refused_preview
            || self.sent_preview.is_some()
            || !model.live_edit_dispatch_available()
        {
            return None;
        }
        let preview = self.preview.as_ref()?;
        let state = model.live_snapshot.as_ref()?;
        if self.held != Some(state.heldselection) || state.assistpending {
            return None;
        }
        let draw = model.live_controls()?;
        let image = draw.native().filter(|image| image.analyzed)?;
        let request = LivePreviewRequest {
            frame: image.frame.clone(),
            editrevision: state.policyrevision,
            preview: preview.clone(),
            binding: image.capture.spatial_binding(),
        };
        self.sent_preview = Some(preview.clone());
        Some(request)
    }
    pub(super) fn settle_preview(&mut self, success: bool) {
        let Some(sent) = self.sent_preview.take() else {
            return;
        };
        if !success {
            self.refused_preview = self.preview.as_ref() == Some(&sent);
        } else if self.preview.as_ref() == Some(&sent) {
            self.preview = None;
        }
    }
    pub(super) fn debounce_elapsed(&mut self, generation: u64) -> bool {
        if !self.preview_debounce || self.preview_generation != generation {
            return false;
        }
        self.preview_debounce = false;
        true
    }
    pub(super) fn flush_debounce(&mut self) {
        self.preview_debounce = false;
    }
    pub(super) fn accepted_seed(&mut self, layer: &LiveAssistLayer) {
        self.history.insert(layer.id.value, layer.clone());
    }
    fn redo_seed<'a>(&'a self, l: &LiveAssistLayer) -> Option<&'a AssistSeed> {
        let confirmed = self.history.get(&l.id.value)?;
        let (a, b) = (&confirmed.recipe, &l.recipe);
        (confirmed.binding == l.binding
            && confirmed.domain == l.domain
            && confirmed.outsidedomain == l.outsidedomain
            && a.color == b.color
            && a.edge == b.edge
            && a.connectivity == b.connectivity
            && a.connected == b.connected
            && a.closedonly == b.closedonly
            && a.seeds.starts_with(&b.seeds))
        .then(|| a.seeds.get(b.seeds.len()))
        .flatten()
    }
    pub(super) fn end_pointer(&mut self) {
        self.pressed = false;
        self.brush_point = None;
    }
    pub(super) fn selected_domain<'a>(
        &self,
        policy: &'a LiveDetectionPolicy,
    ) -> Option<&'a VisualRegion> {
        self.selected(policy)?.1.domain.as_ref()
    }
    pub(super) fn captures(&self) -> bool {
        self.choosing_region || self.tool != ClickTool::Navigate
    }
    pub(super) fn choosing_region(&self) -> bool {
        self.choosing_region
    }
    pub(super) fn continues_paint(&self) -> bool {
        self.pressed && matches!(self.tool, ClickTool::Brush(_))
    }
    pub(super) fn sync(&mut self, model: &ApplicationModel) {
        let hold = model.live_snapshot.as_ref().map(|s| s.heldselection);
        let binding = model
            .live_controls()
            .and_then(|draw| draw.native().map(|image| image.capture.spatial_binding()));
        if hold != self.held
            || binding
                .as_ref()
                .is_some_and(|binding| self.binding.as_ref() != Some(binding))
        {
            self.held = hold;
            self.binding = binding;
            self.choosing_region = false;
            self.preview = None;
            self.preview_debounce = false;
            self.sent_preview = None;
            self.refused_preview = false;
            self.tool = ClickTool::Navigate;
            self.pressed = false;
            self.history.clear();
        }
    }
    pub(super) fn click(
        &mut self,
        model: &ApplicationModel,
        p: &LiveDetectionPolicy,
        draw: &LiveDraw<'_>,
        g: crate::presentation_surface::SurfaceGesture,
    ) -> Option<ClickResult> {
        if !g.sample.pressed || g.kind == crate::presentation_surface::SurfaceGestureKind::Cancel {
            self.pressed = false;
            self.brush_point = None;
            return None;
        }
        let continuing = std::mem::replace(&mut self.pressed, true);
        if g.kind != crate::presentation_surface::SurfaceGestureKind::Pointer
            || (continuing && !matches!(self.tool, ClickTool::Brush(_)))
        {
            return None;
        }
        let image = draw.native()?;
        if self.choosing_region {
            let binding = image.capture.spatial_binding();
            let x = g.sample.content_x + binding.sampled.x as f32;
            let y = g.sample.content_y + binding.sampled.y as f32;
            let region = p.regions.iter().rev().find(|region| {
                let a = &region.area;
                region.enabled
                    && region.binding == binding
                    && x >= a.x as f32
                    && y >= a.y as f32
                    && x < (a.x + a.width) as f32
                    && y < (a.y + a.height) as f32
            })?;
            self.choosing_region = false;
            return Some(ClickResult::Domain(
                self.layer?,
                binding,
                region.area.clone(),
            ));
        }
        let s = model.live_snapshot.as_ref()?;
        if !image.analyzed || !model.live_edit_dispatch_available() || s.assistpending {
            return None;
        }
        let seed = match self.tool {
            ClickTool::Pick => None,
            ClickTool::Seed(op) | ClickTool::Brush(op) => Some(op),
            ClickTool::Navigate => return None,
        };
        let (_, layer) = self.selected(p)?;
        let brush = matches!(self.tool, ClickTool::Brush(_));
        if seed.is_some()
            && (!layer.recipe.connected
                || (!brush
                    && !layer.recipe.color.enabled
                    && layer.recipe.edge.algorithm == AssistEdgeAlgorithm::Bypass)
                || layer.recipe.seeds.len()
                    >= constraint_imageassistrecipeseeds().maximum_items as usize)
        {
            return None;
        }
        if brush {
            let point = (g.sample.content_x as u32, g.sample.content_y as u32);
            if continuing
                && self.brush_point.is_some_and(|last| {
                    let dx = point.0.abs_diff(last.0) as f32;
                    let dy = point.1.abs_diff(last.1) as f32;
                    dx * dx + dy * dy < (layer.recipe.brushradius as f32 * 0.5).max(1.0).powi(2)
                })
            {
                return None;
            }
            self.brush_point = Some(point);
        }
        let click = LiveAssistClick {
            frame: image.frame.clone(),
            layer: layer.id.clone(),
            policyversion: model.settings_snapshot.as_ref()?.livepolicyversion,
            editrevision: s.policyrevision,
            x: g.sample.content_x as u32,
            y: g.sample.content_y as u32,
            seed,
            shape: if brush {
                AssistSeedShape::Brush
            } else {
                AssistSeedShape::Connected
            },
            binding: image.capture.spatial_binding(),
            heldselection: s.heldselection,
        };
        Some(ClickResult::Command(Command::AssistClick(click)))
    }
    pub(super) fn update(
        &mut self,
        model: &ApplicationModel,
        p: &LiveDetectionPolicy,
        owner: Option<u32>,
        a: Action,
    ) -> Option<Result> {
        use Action::*;
        use image_assist::Message as Input;
        if let Editor(Input::AdvancedColor(open)) = a {
            self.advanced_color = open;
            return None;
        }
        if matches!(a, Close) {
            self.close();
            return None;
        }
        if let Select(id) = a {
            if p.layers.iter().any(|l| l.id.value == id) && self.select_layer(model, id) {
                return Some(Result::Preview);
            }
            return None;
        }
        if matches!(a, Add | AddFor(_)) {
            self.tool = ClickTool::Navigate;
            self.choosing_region = false;
            self.end_pointer();
            let mut l = default_liveassistlayer().ok()?;
            l.maskoperation = AssistMaskOperation::Add;
            l.id.value = regions::next_id(p.layers.iter().map(|l| l.id.value))?;
            l.name = format!("Layer {}", l.id.value);
            if let AddFor(key) = a {
                l.name = key.name.value.clone();
                while l.name.len() > constraint_liveassistlayername().maximum_bytes {
                    l.name.pop();
                }
                l.target = Some(key);
            }
            self.select_layer(model, l.id.value);
            self.history.remove(&l.id.value);
            return Some(Result::Edit(layer_edit(
                LiveListOperation::Insert,
                p.layers.len(),
                0,
                Some(l),
            )));
        }
        if matches!(a, Apply | Cancel) {
            if matches!(a, Cancel) {
                self.history.clear();
            }
            return Some(Result::Edit(if matches!(a, Apply) {
                Edit::Apply
            } else {
                Edit::Cancel
            }));
        }
        if matches!(a, ChooseRegion) {
            self.choosing_region = !self.choosing_region;
            self.tool = ClickTool::Navigate;
            self.pressed = false;
            return None;
        }
        if let Editor(Input::ClickTool(tool)) = a {
            self.choosing_region = false;
            if owner == self.layer {
                self.tool = tool;
                self.pressed = false;
            }
            return None;
        }
        if matches!(a, Editor(Input::Finish)) {
            return None;
        }
        if matches!(a, Preview(LiveAssistView::Off)) {
            let state = model.live_snapshot.as_ref()?;
            let mut preview = state.view.preview.clone();
            preview.view = LiveAssistView::Off;
            self.preview = Some(preview);
            self.refused_preview = false;
            return Some(Result::Preview);
        }
        let id = owner?;
        let (i, layer) = p
            .layers
            .iter()
            .enumerate()
            .find(|(_, l)| l.id.value == id)?;
        let mut l = layer.clone();
        let s = model.live_snapshot.as_ref()?;
        match a {
            Visible(visible) => {
                let mut preview = self
                    .preview
                    .clone()
                    .unwrap_or_else(|| s.view.preview.clone());
                preview.hidden.retain(|hidden| {
                    hidden.value != id && p.layers.iter().any(|layer| layer.id == *hidden)
                });
                if !visible {
                    preview.hidden.push(l.id.clone());
                }
                if visible && preview.view == LiveAssistView::Off {
                    preview.view = LiveAssistView::Combined;
                }
                self.preview = Some(preview);
                self.refused_preview = false;
                return Some(Result::Preview);
            }
            Delete => {
                if self.layer == owner {
                    self.close();
                }
                self.history.remove(&l.id.value);
                let mut preview = self
                    .preview
                    .clone()
                    .unwrap_or_else(|| model.live_snapshot.as_ref().unwrap().view.preview.clone());
                if preview.layer == l.id
                    && !matches!(preview.view, LiveAssistView::Off | LiveAssistView::Combined)
                {
                    preview.view = LiveAssistView::Off;
                    self.preview = Some(preview);
                    self.refused_preview = false;
                }
                return Some(Result::Edit(layer_edit(
                    LiveListOperation::Remove,
                    i,
                    0,
                    None,
                )));
            }
            Move(by) => {
                return Some(Result::Edit(layer_edit(
                    LiveListOperation::Move,
                    i,
                    i.checked_add_signed(isize::from(by))?,
                    None,
                )));
            }
            Reset => {
                l = default_liveassistlayer().ok()?;
                l.maskoperation = AssistMaskOperation::Add;
                l.id = layer.id.clone();
                l.name = layer.name.clone();
                self.history.remove(&l.id.value);
            }
            Enabled(v) => l.enabled = v,
            Name(v) => {
                if v.len() > constraint_liveassistlayername().maximum_bytes {
                    return None;
                }
                l.name = v;
            }
            DetectionDomain(v) => l.detectiondomain = v,
            AllowCutoff(v) => l.allowcutoff = v,
            MaskOperation(v) => {
                l.maskoperation = v;
                l.polarity = AssistPolarity::Amplify;
            }
            TouchingMaskOnly(v) => l.touchingmaskonly = v,
            CreateMask(v) => {
                l.createmask = v;
                if v {
                    l.detectiondomain = false;
                    l.outsidedomain = false;
                    l.maskoperation = AssistMaskOperation::Add;
                    l.polarity = AssistPolarity::Amplify;
                }
            }
            Target(t) => {
                if t.is_none() {
                    l.createmask = false;
                }
                l.target = t;
            }
            Domain(Some((binding, area))) => {
                let draw = model.live_controls()?;
                if draw.native()?.capture.spatial_binding() != binding
                    || (!l.recipe.seeds.is_empty() && l.binding.as_ref() != Some(&binding))
                {
                    return None;
                }
                l.binding = Some(binding);
                l.domain = Some(area);
                if let Some(target) = p
                    .regions
                    .iter()
                    .find(|r| {
                        r.enabled
                            && Some(&r.binding) == l.binding.as_ref()
                            && Some(&r.area) == l.domain.as_ref()
                    })
                    .and_then(|r| r.target.as_ref())
                {
                    l.target = Some(target.clone());
                }
            }
            Domain(None) => {
                l.createmask = false;
                l.domain = None;
                l.outsidedomain = false;
                if l.recipe.seeds.is_empty() {
                    l.binding = None;
                }
            }
            Outside(value) => l.outsidedomain = l.domain.is_some() && value,
            Editor(Input::Edit(image_assist::Change::Recipe(change))) => {
                change.apply(&mut l.recipe)
            }
            Editor(Input::Edit(image_assist::Change::Invert(value))) => l.inverted = value,
            Editor(Input::Undo) => {
                if !self.history.contains_key(&l.id.value)
                    && let Some(installed) = model
                        .settings_snapshot
                        .as_ref()?
                        .settingsstate
                        .workflows
                        .live
                        .policy
                        .layers
                        .iter()
                        .find(|row| row.id == l.id)
                {
                    self.history.insert(l.id.value, installed.clone());
                }
                l.recipe.seeds.pop()?;
            }
            Editor(Input::Redo) => l.recipe.seeds.push(self.redo_seed(layer)?.clone()),
            Preview(_) | Editor(Input::Edit(image_assist::Change::Opacity(_))) => {
                let continuous = matches!(a, Editor(Input::Edit(image_assist::Change::Opacity(_))));
                let mut preview = self
                    .preview
                    .clone()
                    .unwrap_or_else(|| s.view.preview.clone());
                preview.layer = l.id.clone();
                match a {
                    Preview(mode) => {
                        preview.view = mode;
                        // Selecting a diagnostic must reveal its layer, even
                        // when it was hidden in the combined overlay.
                        preview.hidden.retain(|hidden| hidden != &l.id);
                    }
                    Editor(Input::Edit(image_assist::Change::Opacity(v))) => preview.opacity = v,
                    _ => unreachable!(),
                }
                self.preview = Some(preview);
                self.refused_preview = false;
                self.preview_debounce = continuous;
                if continuous {
                    self.preview_generation = self.preview_generation.wrapping_add(1).max(1);
                    return Some(Result::PreviewDebounced(self.preview_generation));
                }
                return Some(Result::Preview);
            }
            _ => return None,
        }
        Some(Result::Edit(layer_edit(
            LiveListOperation::Replace,
            i,
            0,
            Some(l),
        )))
    }
    pub(super) fn view<'a>(
        &self,
        model: &'a ApplicationModel,
        p: &'a LiveDetectionPolicy,
        pending: bool,
        dirty: bool,
        draw: Option<&LiveDraw<'_>>,
    ) -> Element<'a, Message> {
        let Some(s) = &model.live_snapshot else {
            return status_text("Waiting for Live").into();
        };
        let image = draw
            .and_then(LiveDraw::native)
            .filter(|image| image.analyzed);
        let selected_layer = self.layer;
        let dispatch = move |action| match (selected_layer, &action) {
            (
                _,
                Action::Add
                | Action::Select(_)
                | Action::Close
                | Action::Apply
                | Action::Cancel
                | Action::Preview(LiveAssistView::Off),
            )
            | (None, _) => Message::Assist(action),
            (Some(id), _) => Message::AssistLayer(id, action),
        };
        let select = |id: String, label: String, selected: bool, action: Option<Action>| {
            choice(
                format!("live.assist.{id}"),
                label,
                selected,
                action.map(dispatch),
            )
        };
        let active_preview = self.preview.as_ref().unwrap_or(&s.view.preview);
        let previews = LIVE_ASSIST_VIEW_VALUES
            .iter()
            .fold(row![].spacing(4), |row, &v| {
                let label = match v {
                    LiveAssistView::Off => "Off",
                    LiveAssistView::Combined => "All layers",
                    LiveAssistView::Layer => "Selected layer",
                    LiveAssistView::Selection => "Selected pixels",
                    LiveAssistView::Suppression => "Suppression group",
                    LiveAssistView::Edges => "Edge outlines",
                    LiveAssistView::EdgesBlackWhite => return row,
                };
                row.push(select(
                    format!("view.{v:?}"),
                    label.into(),
                    active_preview.view == v,
                    (image.is_some()
                        && !pending
                        && (v == LiveAssistView::Off || self.selected(p).is_some())
                        && (v != LiveAssistView::Edges
                            || self.selected(p).is_some_and(|(_, layer)| {
                                layer.recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass
                            })))
                    .then_some(Action::Preview(v)),
                ))
            });
        let mut fields = column![
            crate::view::shared::card_section(
                "Workspace overlay",
                crate::view::shared::CardHeading::H3,
                column![
                    container(
                        checkbox(active_preview.view == LiveAssistView::EdgesBlackWhite)
                            .label("Black & white edge preview")
                            .on_toggle_maybe((!pending && (active_preview.view == LiveAssistView::EdgesBlackWhite
                                || (image.is_some() && self.selected(p).is_some_and(|(_, layer)|
                                    layer.enabled && layer.recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass))))
                                .then_some(move |enabled| dispatch(Action::Preview(if enabled {
                                    LiveAssistView::EdgesBlackWhite
                                } else {
                                    LiveAssistView::Off
                                }))))
                    ).id("live.assist.view.EdgesBlackWhite"),
                    text("Shows the selected layer’s edge map. Choose Canny, Sobel or Scharr in Edge detection below.")
                        .size(12).style(crate::fluent_theme::text_secondary),
                    previews.wrap(),
                    text("Preview only · Orange selects · Blue suppresses")
                        .size(12)
                        .style(crate::fluent_theme::text_secondary)
                ]
                .spacing(6)
            ),
            crate::view::shared::card_section_divider(),
            text("Layers · applied top to bottom").size(14),
            select(
                "add".into(),
                "Add layer".into(),
                false,
                (p.layers.len() < constraint_livedetectionpolicylayers().maximum_items)
                    .then_some(Action::Add)
            ),
            keyed_column(p.layers.iter().enumerate().map(|(index, l)| {
                let visible = active_preview.view != LiveAssistView::Off
                    && !active_preview
                        .hidden
                        .iter()
                        .any(|id| id.value == l.id.value);
                (
                    l.id.value,
                    row![
                        select(
                            format!("layer.{}", l.id.value),
                            format!(
                                "Edit · {}. {}{}",
                                index + 1,
                                if l.name.is_empty() {
                                    format!("Layer {}", l.id.value)
                                } else {
                                    l.name.clone()
                                },
                                if l.enabled { "" } else { " · disabled" }
                            ),
                            self.layer == Some(l.id.value),
                            Some(Action::Select(l.id.value))
                        ),
                        choice(
                            format!("live.assist.{}.visible", l.id.value),
                            if visible { "Hide" } else { "Show" },
                            visible,
                            Some(Message::AssistLayer(l.id.value, Action::Visible(!visible))),
                        ),
                        choice(
                            format!("live.assist.{}.delete", l.id.value),
                            "Delete",
                            false,
                            Some(Message::AssistLayer(l.id.value, Action::Delete)),
                        ),
                        choice(
                            format!("live.assist.{}.edges", l.id.value),
                            "Edges",
                            active_preview.view == LiveAssistView::Edges && active_preview.layer == l.id,
                            (image.is_some() && !pending && l.enabled && l.recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass)
                                .then_some(Message::AssistLayer(l.id.value, Action::Preview(LiveAssistView::Edges))),
                        )
                    ]
                    .spacing(4)
                    .wrap()
                    .into(),
                )
            }))
        ]
        .spacing(6);
        if p.layers.is_empty() {
            fields = fields.push(text("Add a layer to select pixels, refine detections, or create a class-labeled mask.")
                .size(12).style(crate::fluent_theme::text_secondary));
        }
        if let Some((i, l)) = self.selected(p) {
            let suppress_color = live_assist_suppresses_color(l.polarity, l.recipe.color.enabled);
            let id = l.id.value;
            let prefix = format!("live.assist.layer.{id}");
            let mut scopes = row![select(
                format!("{id}.all"),
                "All classes".into(),
                l.target.is_none(),
                Some(Action::Target(None))
            )]
            .spacing(4);
            for key in model
                .live_catalog_rows
                .iter()
                .filter_map(|r| r.key.as_ref())
            {
                scopes = scopes.push(select(
                    format!("{id}.class.{}.{}", key.catalog, key.name.value),
                    key.name.value.clone(),
                    l.target.as_ref() == Some(key),
                    Some(Action::Target(Some(key.clone()))),
                ));
            }
            let mut domain = row![select(
                format!("{id}.whole"),
                "Whole image".into(),
                l.domain.is_none(),
                Some(Action::Domain(None))
            )]
            .spacing(4);
            if let Some(image) = draw.and_then(LiveDraw::native) {
                let binding = image.capture.spatial_binding();
                for region in p
                    .regions
                    .iter()
                    .filter(|region| region.enabled && region.binding == binding)
                {
                    let same_binding = l.binding.as_ref() == Some(&region.binding);
                    let action = (l.recipe.seeds.is_empty() || same_binding).then(|| {
                        Action::Domain(Some((region.binding.clone(), region.area.clone())))
                    });
                    domain = domain.push(select(
                        format!("{id}.domain.{}", region.id.value),
                        format!("Region {}", region.id.value),
                        same_binding && l.domain.as_ref() == Some(&region.area),
                        action,
                    ));
                }
            }
            let layer_fields = column![]
                .spacing(6)
                .push(
                    row![
                        text("Layer settings").size(16).width(iced::Length::Fill),
                        select(
                            "close".into(),
                            "Close editor".into(),
                            false,
                            Some(Action::Close)
                        ),
                    ]
                    .spacing(6)
                    .align_y(iced::Alignment::Center),
                )
                .push(
                    text_input("Layer name", &l.name)
                        .id(format!("{prefix}.name"))
                        .on_input(move |name| Message::AssistLayer(id, Action::Name(name))),
                )
                .push(
                    container(
                        checkbox(l.enabled)
                            .label("Enable layer")
                            .on_toggle(move |v| Message::AssistLayer(id, Action::Enabled(v))),
                    )
                    .id(format!("{prefix}.enabled")),
                )
                .push(
                    row![
                        select(
                            format!("{id}.up"),
                            "Move up".into(),
                            false,
                            (i > 0).then_some(Action::Move(-1))
                        ),
                        select(
                            format!("{id}.down"),
                            "Move down".into(),
                            false,
                            (i + 1 < p.layers.len()).then_some(Action::Move(1))
                        ),
                        select(
                            format!("{id}.reset"),
                            "Reset layer".into(),
                            false,
                            Some(Action::Reset)
                        )
                    ]
                    .spacing(4)
                    .wrap(),
                )
                .push(text("Target class").size(14))
                .push(scopes.wrap())
                .push(text("Limit to region").size(14))
                .push(domain.wrap())
                .push(
                    container(
                        checkbox(l.allowcutoff)
                            .label("Allow cutoff")
                            .on_toggle_maybe(l.domain.as_ref().filter(|_| !l.outsidedomain).map(
                                |_| {
                                    move |value| {
                                        Message::AssistLayer(id, Action::AllowCutoff(value))
                                    }
                                },
                            )),
                    )
                    .id(format!("{prefix}.allow-cutoff")),
                )
                .push(
                    row![
                        select(
                            format!("{id}.refine"),
                            "Refine detections".into(),
                            !l.createmask,
                            Some(Action::CreateMask(false))
                        ),
                        select(
                            format!("{id}.create"),
                            "Build masks in region".into(),
                            l.createmask,
                            (l.target.is_some() && l.domain.is_some())
                                .then_some(Action::CreateMask(true))
                        ),
                    ]
                    .spacing(4)
                    .wrap(),
                )
                .push(
                    container(
                        checkbox(l.detectiondomain)
                            .label("Inside detected boxes")
                            .on_toggle_maybe((!l.createmask).then_some(move |value| {
                                Message::AssistLayer(id, Action::DetectionDomain(value))
                            })),
                    )
                    .id(format!("{prefix}.detections")),
                )
                .push(crate::view::shared::card_section_divider())
                .push(text("Mask operation").size(14))
                .push(
                    ASSIST_MASK_OPERATION_VALUES
                        .iter()
                        .fold(row![].spacing(4), |row, &op| {
                            row.push(select(
                                format!("{id}.mask.{op:?}"),
                                match op {
                                    AssistMaskOperation::None => "Preview only",
                                    AssistMaskOperation::Add => "Add pixels",
                                    AssistMaskOperation::Subtract => "Suppress pixels",
                                    AssistMaskOperation::Intersect => "Keep selected",
                                    AssistMaskOperation::Replace => "Replace mask",
                                }
                                .into(),
                                if suppress_color {
                                    op == AssistMaskOperation::Subtract
                                } else {
                                    l.maskoperation == op
                                },
                                Some(Action::MaskOperation(op)),
                            ))
                        })
                        .wrap(),
                )
                .push(
                    container(
                        checkbox(l.touchingmaskonly)
                            .label(
                                if suppress_color
                                    || l.maskoperation == AssistMaskOperation::Subtract
                                {
                                    "Only islands touching prior suppression"
                                } else {
                                    "Only islands touching the current mask"
                                },
                            )
                            .on_toggle_maybe((!l.recipe.hint.enabled).then_some(move |value| {
                                Message::AssistLayer(id, Action::TouchingMaskOnly(value))
                            })),
                    )
                    .id(format!("{prefix}.touching-mask")),
                )
                .push(
                    row![
                        select(
                            format!("{id}.choose-region"),
                            "Use drawn region".into(),
                            self.choosing_region,
                            draw.and_then(LiveDraw::native)
                                .filter(|image| p.regions.iter().any(|region| region.enabled
                                    && region.binding == image.capture.spatial_binding()))
                                .map(|_| Action::ChooseRegion)
                        ),
                        select(
                            format!("{id}.inside"),
                            "Inside".into(),
                            !l.outsidedomain,
                            l.domain.as_ref().map(|_| Action::Outside(false))
                        ),
                        select(
                            format!("{id}.outside"),
                            "Outside".into(),
                            l.outsidedomain,
                            l.domain
                                .as_ref()
                                .filter(|_| !l.createmask)
                                .map(|_| Action::Outside(true))
                        ),
                    ]
                    .spacing(4)
                    .wrap(),
                );
            let editor = image_assist::Editor {
                advanced_color: self.advanced_color,
                id: prefix,
                recipe: &l.recipe,
                inverted: l.inverted,
                opacity: self.preview.as_ref().unwrap_or(&s.view.preview).opacity,
                opacity_bounds: constraint_liveassistpreviewopacity(),
                opacity_enabled: false,
                tool: self.tool,
                can_click: image.is_some() && !s.assistpending,
                can_redo: self.redo_seed(l).is_some(),
            };
            fields = fields
                .push(crate::view::shared::card_section_divider())
                .push(keyed_column([(
                    id,
                    layer_fields
                        .push(crate::view::shared::card_section_divider())
                        .push(
                            editor
                                .view()
                                .map(move |m| Message::AssistLayer(id, Action::Editor(m))),
                        )
                        .into(),
                )]));
        }
        fields = fields.push(scalar(
            "live.assist.opacity".into(),
            "Overlay opacity",
            active_preview.opacity,
            bounds(constraint_liveassistpreviewopacity()),
            0.01,
            move |v| {
                dispatch(Action::Editor(image_assist::Message::Edit(
                    image_assist::Change::Opacity(v),
                )))
            },
            Message::Assist(Action::Editor(image_assist::Message::Finish)),
        ));
        fields
            .push(crate::view::shared::card_section_divider())
            .push(
                row![
                    select(
                        "apply".into(),
                        "Save assist settings".into(),
                        false,
                        dirty.then_some(Action::Apply)
                    ),
                    select(
                        "cancel".into(),
                        "Discard changes".into(),
                        false,
                        dirty.then_some(Action::Cancel)
                    )
                ]
                .spacing(4)
                .wrap(),
            )
            .into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn preview_selection_settles_the_request_that_was_actually_sent() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut editor = Editor::default();
        let mut policy = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
        for id in [1, 2] {
            let mut layer = default_liveassistlayer().unwrap();
            layer.id.value = id;
            policy.layers.push(layer);
        }
        editor.update(
            &model,
            &policy,
            Some(1),
            Action::Preview(LiveAssistView::Edges),
        );
        editor.sent_preview = editor.preview.clone();
        editor.update(&model, &policy, None, Action::Select(2));
        editor.settle_preview(false);
        assert!(!editor.refused_preview);
        assert_eq!(editor.preview.as_ref().unwrap().layer.value, 2);
        editor.sent_preview = editor.preview.clone();
        editor.settle_preview(false);
        assert!(editor.refused_preview);
        editor.update(&model, &policy, None, Action::Select(2));
        assert!(!editor.refused_preview);
        editor.update(&model, &policy, Some(2), Action::Delete);
        assert_eq!(editor.preview.as_ref().unwrap().view, LiveAssistView::Off);
    }

    #[test]
    fn class_shortcut_creates_an_independent_targeted_layer() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut policy = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
        let mut editor = Editor::default();
        for name in ["scope", "reticle", "center dot"] {
            let key = LiveClassKey {
                catalog: policy.layers.len() as u64 + 1,
                name: ClassName { value: name.into() },
            };
            let Some(Result::Edit(Edit::Mutation(Mutation::LiveLayerEdit(edit), _))) =
                editor.update(&model, &policy, None, Action::AddFor(key.clone()))
            else {
                panic!("expected targeted layer insertion");
            };
            let layer = edit.value.unwrap();
            assert_eq!(layer.target, Some(key));
            assert_eq!(layer.name, name);
            assert!(!layer.recipe.color.enabled);
            assert!(!policy.layers.iter().any(|old| old.id == layer.id));
            policy.layers.push(layer);
        }
    }
    #[test]
    fn restored_seed_requires_the_original_eligibility_and_off_survives_removal() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.live_snapshot.as_mut().unwrap().hold = LiveHoldPhase::Held;
        let mut editor = Editor::default();
        let mut l = default_liveassistlayer().unwrap();
        l.recipe.seeds.push(AssistSeed {
            operation: AssistSeedOperation::Add,
            x: 2,
            y: 3,
            shape: AssistSeedShape::Connected,
        });
        editor.accepted_seed(&l);
        l.recipe.seeds.clear();
        assert!(editor.redo_seed(&l).is_some());
        l.recipe.connected = !l.recipe.connected;
        assert!(editor.redo_seed(&l).is_none());
        let policy = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy;
        assert!(matches!(
            editor.update(&model, policy, None, Action::Preview(LiveAssistView::Off)),
            Some(Result::Preview)
        ));
        let mut authored = policy.clone();
        authored.layers.push(l.clone());
        let opacity = Action::Editor(image_assist::Message::Edit(image_assist::Change::Opacity(
            0.35,
        )));
        assert!(matches!(
            editor.update(&model, &authored, Some(l.id.value), opacity),
            Some(Result::PreviewDebounced(1))
        ));
        assert!(!editor.debounce_elapsed(0));
        assert!(editor.preview_debounce);
        assert!(editor.debounce_elapsed(1));
        assert!(!editor.debounce_elapsed(1));
        let preview = editor.preview.as_ref().unwrap();
        assert_eq!((&preview.layer, preview.opacity), (&l.id, 0.35));
        model.live_snapshot.as_mut().unwrap().hold = LiveHoldPhase::Following;
        assert!(matches!(
            editor.update(
                &model,
                &authored,
                Some(l.id.value),
                Action::Preview(LiveAssistView::Edges)
            ),
            Some(Result::Preview)
        ));
        assert_eq!(editor.preview.as_ref().unwrap().view, LiveAssistView::Edges);
        editor.reset();
        assert!(matches!(
            editor.update(
                &model,
                &authored,
                Some(l.id.value),
                Action::Editor(image_assist::Message::Edit(image_assist::Change::Opacity(
                    0.7
                )))
            ),
            Some(Result::PreviewDebounced(2))
        ));
        assert!(!editor.debounce_elapsed(1));
        assert!(editor.debounce_elapsed(2));
    }
}
