use super::{
    Command, Message,
    classes::{Edit, Mutation},
    regions,
};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{
    Choices,
    image_assist::{self, ClickTool, ScalarActions, Scale, bounds},
};
use crate::view_model::{ApplicationModel, LiveDraw};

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
pub(crate) struct LiveAssist<'a> {
    pub(crate) preview: Option<&'a LiveAssistPreview>,
    pub(crate) modes: Choices<LiveAssistView>,
    pub(crate) can_preview: bool,
    pub(crate) can_select: bool,
    pub(crate) can_edges: bool,
    pub(crate) can_monochrome: bool,
    pub(crate) layers: LayerRows<'a>,
    pub(crate) add: bool,
    pub(crate) detail: Option<&'a LiveAssistLayer>,
    pub(crate) detail_index: usize,
    pub(crate) open: bool,
    pub(crate) up: bool,
    pub(crate) down: bool,
    pub(crate) targets: regions::LiveTargets<'a>,
    pub(crate) domains: Domains<'a>,
    pub(crate) choosing: bool,
    pub(crate) suppress: bool,
    pub(crate) operations: Choices<AssistMaskOperation>,
    pub(crate) opacity: Option<Scale>,
    pub(crate) dirty: bool,
}

impl crate::studio::Page for LiveAssist<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

pub(crate) struct LayerRows<'a> {
    layers: &'a [LiveAssistLayer],
    selected: Option<u32>,
    preview: Option<&'a LiveAssistPreview>,
}

pub(crate) struct LayerRow<'a> {
    pub(crate) number: usize,
    pub(crate) layer: &'a LiveAssistLayer,
    pub(crate) selected: bool,
    pub(crate) visible: bool,
    pub(crate) edges: bool,
}

impl LayerRows<'_> {
    pub(crate) fn is_empty(&self) -> bool {
        self.layers.is_empty()
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = LayerRow<'_>> {
        self.layers
            .iter()
            .enumerate()
            .map(|(index, layer)| LayerRow {
                number: index + 1,
                layer,
                selected: self.selected == Some(layer.id.value),
                visible: self.preview.is_some_and(|p| {
                    p.view != LiveAssistView::Off && !p.hidden.contains(&layer.id)
                }),
                edges: self
                    .preview
                    .is_some_and(|p| p.view == LiveAssistView::Edges && p.layer == layer.id),
            })
    }
}

pub(crate) struct Domains<'a> {
    regions: &'a [LivePolicyRegion],
    layer: Option<&'a LiveAssistLayer>,
    binding: Option<LiveSpatialBinding>,
}

pub(crate) struct Domain<'a> {
    pub(crate) region: &'a LivePolicyRegion,
    pub(crate) enabled: bool,
    pub(crate) selected: bool,
}

impl Domains<'_> {
    pub(crate) fn is_empty(&self) -> bool {
        self.iter().next().is_none()
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = Domain<'_>> {
        self.regions.iter().filter_map(|region| {
            let layer = self.layer?;
            if !region.enabled || Some(&region.binding) != self.binding.as_ref() {
                return None;
            }
            let same_binding = layer.binding.as_ref() == Some(&region.binding);
            Some(Domain {
                region,
                enabled: layer.recipe.seeds.is_empty() || same_binding,
                selected: same_binding && layer.domain.as_ref() == Some(&region.area),
            })
        })
    }
}

#[derive(Default)]
pub(super) struct Editor {
    advanced_color: bool,
    layer: Option<u32>,
    collapsed_layer: Option<u32>,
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
    pub(super) debounce: crate::view::shared::debounce::TrailingDebounce,
}
pub(super) enum ClickResult {
    Command(Command),
    Domain(u32, LiveSpatialBinding, VisualRegion),
}
pub(super) enum Result {
    Edit(Edit),
    Preview,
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
        self.debounce.disarm();
        *self = Self {
            debounce: self.debounce,
            ..Self::default()
        };
    }
    fn select_layer(&mut self, model: &ApplicationModel, id: u32) -> bool {
        self.layer = Some(id);
        self.collapsed_layer = None;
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
        self.collapsed_layer = self.layer.take();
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
        self.debounce.disarm();
        self.sent_preview = None;
        self.refused_preview = self.preview.is_some();
        self.history.clear();
        self.pressed = false;
    }
    pub(super) fn next_preview(&mut self, model: &ApplicationModel) -> Option<LivePreviewRequest> {
        if self.debounce.pending().is_some()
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
            self.debounce.disarm();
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
                if continuous {
                    self.debounce.arm(super::INPUT_DEBOUNCE_MS);
                    return None;
                }
                self.debounce.disarm();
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
        use crate::studio::live_assist::{self, Action as Input};
        let snapshot = model.live_snapshot.as_ref();
        let image = draw.and_then(LiveDraw::native);
        let analyzed = image.is_some_and(|image| image.analyzed);
        let preview = snapshot.map(|s| self.preview.as_ref().unwrap_or(&s.view.preview));
        let retained = self.layer.or(self.collapsed_layer);
        let displayed = p
            .layers
            .iter()
            .enumerate()
            .find(|(_, layer)| Some(layer.id.value) == retained);
        let detail = displayed.map(|(_, layer)| layer);
        let selected = self.selected(p).map(|(_, layer)| layer);
        let edge = selected.is_some_and(|l| l.recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass);
        let suppress = detail
            .is_some_and(|l| live_assist_suppresses_color(l.polarity, l.recipe.color.enabled));
        let active = preview.map(|value| value.view);
        let assist = LiveAssist {
            preview,
            modes: Choices::new(LIVE_ASSIST_VIEW_VALUES, active),
            can_preview: analyzed && !pending,
            can_select: selected.is_some(),
            can_edges: edge,
            can_monochrome: !pending
                && (active == Some(LiveAssistView::EdgesBlackWhite)
                    || (analyzed && edge && selected.is_some_and(|l| l.enabled))),
            layers: LayerRows {
                layers: &p.layers,
                selected: self.layer,
                preview,
            },
            add: p.layers.len() < constraint_livedetectionpolicylayers().maximum_items,
            detail,
            detail_index: displayed.map_or(0, |(i, _)| i),
            open: self.layer.is_some(),
            up: displayed.is_some_and(|(i, _)| i > 0),
            down: displayed.is_some_and(|(i, _)| i + 1 < p.layers.len()),
            targets: regions::LiveTargets {
                rows: &model.live_catalog_rows,
                assigned: detail.and_then(|l| l.target.as_ref()),
                editable: true,
                allow_all: true,
                clear: true,
            },
            domains: Domains {
                regions: &p.regions,
                layer: detail,
                binding: image.map(|i| i.capture.spatial_binding()),
            },
            choosing: self.choosing_region,
            suppress,
            operations: Choices::new(
                ASSIST_MASK_OPERATION_VALUES,
                detail.map(|layer| {
                    if suppress {
                        AssistMaskOperation::Subtract
                    } else {
                        layer.maskoperation
                    }
                }),
            ),
            opacity: preview.map(|p| {
                Scale::new(
                    None,
                    p.opacity,
                    bounds(constraint_liveassistpreviewopacity()),
                    0.01,
                )
            }),
            dirty,
        };
        let editor = detail.zip(snapshot).map(|(layer, s)| {
            image_assist::Editor {
                advanced_color: self.advanced_color,
                id: format!("live.assist.layer.{}", layer.id.value),
                recipe: &layer.recipe,
                inverted: layer.inverted,
                suppress: suppress || layer.maskoperation == AssistMaskOperation::Subtract,
                opacity: self.preview.as_ref().unwrap_or(&s.view.preview).opacity,
                opacity_bounds: constraint_liveassistpreviewopacity(),
                opacity_enabled: false,
                tool: self.tool,
                can_click: analyzed && !s.assistpending,
                can_redo: self.redo_seed(layer).is_some(),
            }
            .view()
        });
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
        live_assist::view(
            &live_assist::State::default(),
            &assist,
            &ScalarActions { finish: true },
            editor,
        )
        .map(move |input| {
            let opacity = |value| {
                Action::Editor(image_assist::Message::Edit(image_assist::Change::Opacity(
                    value,
                )))
            };
            dispatch(match input {
                Input::AssistEdit(action) => action,
                Input::AssistLayer(id, action) => return Message::AssistLayer(id, action),
                Input::AssistEditor(id, message) => {
                    return Message::AssistLayer(id, Action::Editor(message));
                }
                Input::AssistMonochrome(value) => Action::Preview(if value {
                    LiveAssistView::EdgesBlackWhite
                } else {
                    LiveAssistView::Off
                }),
                Input::AssistTargetsClear => Action::Target(None),
                Input::AssistTargetsChoose(key) => Action::Target(Some(key)),
                Input::AssistDomain(binding, area) => Action::Domain(Some((binding, area))),
                Input::ActionsInteger(_target, value) => opacity(value as f32),
                Input::ActionsChange(_target, value) => opacity(value),
                Input::ActionsFinish => {
                    return Message::Assist(Action::Editor(image_assist::Message::Finish));
                }
            })
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn preview_selection_settles_the_request_that_was_actually_sent() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut editor = Editor::default();
        // CLEANUP-IGNORE: This test clones canonical installed policy for independent preview state; the field access is not a second policy implementation.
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
        // CLEANUP-IGNORE: This test clones canonical installed policy for targeted insertion; the field access is not a second policy implementation.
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
        assert!(
            editor
                .update(&model, &authored, Some(l.id.value), opacity)
                .is_none()
        );
        assert_eq!(editor.debounce.pending(), Some((1, 100)));
        assert!(!editor.debounce.expire(0));
        assert!(editor.debounce.pending().is_some());
        assert!(editor.debounce.expire(1));
        assert!(!editor.debounce.expire(1));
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
        assert!(
            editor
                .update(
                    &model,
                    &authored,
                    Some(l.id.value),
                    Action::Editor(image_assist::Message::Edit(image_assist::Change::Opacity(
                        0.7
                    ))),
                )
                .is_none()
        );
        assert_eq!(editor.debounce.pending(), Some((2, 100)));
        assert!(!editor.debounce.expire(1));
        assert!(editor.debounce.expire(2));
    }
}
