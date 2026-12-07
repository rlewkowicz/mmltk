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
use iced::widget::{checkbox, column, container, keyed_column, row, text};

#[derive(Debug, Clone)]
pub enum Action {
    Add,
    Select(u32),
    Delete,
    Move(i8),
    Reset,
    Enabled(bool),
    Target(Option<LiveClassKey>),
    Domain(Option<(LiveSpatialBinding, VisualRegion)>),
    Outside(bool),
    ChooseRegion,
    Polarity(AssistPolarity),
    Strength(f32),
    Gain(f32),
    Editor(image_assist::Message),
    Preview(LiveAssistView),
    Apply,
    Cancel,
    UseSwatch(AnnotationColor),
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Slider {
    Gain,
    Strength(u32),
    Field(u32, image_assist::Slider),
}

impl Action {
    pub(super) fn reserves_policy(&self, owner: Option<u32>, policy: &LiveDetectionPolicy) -> bool {
        use image_assist::{Change, Message as Input};
        match self {
            Self::Add | Self::Gain(_) | Self::Apply | Self::Cancel => true,
            Self::Delete
            | Self::Move(_)
            | Self::Reset
            | Self::Enabled(_)
            | Self::Target(_)
            | Self::Domain(_)
            | Self::Outside(_)
            | Self::Polarity(_)
            | Self::Strength(_)
            | Self::UseSwatch(_)
            | Self::Editor(
                Input::Undo | Input::Redo | Input::Edit(Change::Recipe(_) | Change::Invert(_)),
            ) => owner.is_some_and(|id| policy.layers.iter().any(|layer| layer.id.value == id)),
            Self::Select(_)
            | Self::ChooseRegion
            | Self::Preview(_)
            | Self::Editor(Input::ClickTool(_) | Input::Finish | Input::Edit(Change::Opacity(_))) => {
                false
            }
        }
    }
    pub(super) fn slider(&self, owner: Option<u32>) -> Option<Slider> {
        match self {
            Self::Gain(_) => Some(Slider::Gain),
            Self::Strength(_) => Some(Slider::Strength(owner?)),
            Self::Editor(image_assist::Message::Edit(change)) => {
                Some(Slider::Field(owner?, change.slider()?))
            }
            _ => None,
        }
    }
}
#[derive(Default)]
pub(super) struct Editor {
    layer: Option<u32>,
    tool: ClickTool,
    pressed: bool,
    choosing_region: bool,
    brush_point: Option<(u32, u32)>,
    history: std::collections::BTreeMap<u32, LiveAssistLayer>,
    held: Option<u64>,
    click: Option<LiveAssistClick>,
    preview: Option<LiveAssistPreview>,
    sent_preview: Option<LiveAssistPreview>,
    refused_preview: bool,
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
fn applied_view(image: &LiveImageMetadata, state: &LiveSnapshot) -> bool {
    image.view == state.view
        && (state.view.preview.view == LiveAssistView::Off || image.previewapplied)
}

impl Editor {
    fn selected<'a>(&self, p: &'a LiveDetectionPolicy) -> Option<(usize, &'a LiveAssistLayer)> {
        p.layers
            .iter()
            .enumerate()
            .find(|(_, l)| Some(l.id.value) == self.layer)
    }
    pub(super) fn disconnect(&mut self) {
        self.sent_preview = None;
        self.refused_preview = self.preview.is_some();
        self.click = None;
        self.history.clear();
        self.pressed = false;
    }
    pub(super) fn next_preview(&mut self, model: &ApplicationModel) -> Option<LivePreviewRequest> {
        if self.refused_preview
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
            self.refused_preview = true;
        } else if self.preview.as_ref() == Some(&sent) {
            self.preview = None;
        }
    }
    pub(super) fn accepted_seed(&mut self, layer: &LiveAssistLayer) {
        self.history.insert(layer.id.value, layer.clone());
    }
    pub(super) fn admitted_click(&mut self, request: LiveAssistClick) {
        self.click = Some(request);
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
    pub(super) fn continues_paint(&self) -> bool {
        self.pressed && matches!(self.tool, ClickTool::Brush(_))
    }
    pub(super) fn sync(&mut self, model: &ApplicationModel) {
        let hold = model.live_snapshot.as_ref().map(|s| s.heldselection);
        if hold != self.held {
            self.held = hold;
            self.choosing_region = false;
            self.preview = None;
            self.sent_preview = None;
            self.refused_preview = false;
            self.click = None;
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
        let s = model.live_snapshot.as_ref()?;
        let image = draw.native().filter(|image| image.analyzed)?;
        if !model.live_edit_dispatch_available() || !applied_view(image, s) || s.assistpending {
            return None;
        }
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
        };
        Some(ClickResult::Command(Command::AssistClick(
            click,
            s.heldselection,
            image.capture.spatial_binding(),
        )))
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
        if let Select(id) = a {
            if let Some(layer) = p.layers.iter().find(|l| l.id.value == id) {
                self.layer = Some(id);
                self.tool = ClickTool::Navigate;
                self.choosing_region = false;
                let mut preview = self
                    .preview
                    .clone()
                    .unwrap_or_else(|| model.live_snapshot.as_ref().unwrap().view.preview.clone());
                if preview.view != LiveAssistView::Off {
                    preview.layer = layer.id.clone();
                    preview.target = layer.target.clone();
                    self.preview = Some(preview);
                    self.refused_preview = false;
                    return Some(Result::Preview);
                }
            }
            return None;
        }
        if matches!(a, Add) {
            let mut l = default_liveassistlayer().ok()?;
            l.id.value = regions::next_id(p.layers.iter().map(|l| l.id.value))?;
            self.layer = Some(l.id.value);
            self.history.remove(&l.id.value);
            return Some(Result::Edit(layer_edit(
                LiveListOperation::Insert,
                p.layers.len(),
                0,
                Some(l),
            )));
        }
        if let Gain(gain) = a {
            return Some(Result::Edit(Edit::Mutation(
                Mutation::LiveGainEdit(LiveGainEdit { gain }),
                LiveEditDelivery::Preview,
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
            Delete => {
                if self.layer == owner {
                    self.layer = None;
                    self.tool = ClickTool::Navigate;
                }
                self.history.remove(&l.id.value);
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
                l.id = layer.id.clone();
                self.history.remove(&l.id.value);
            }
            Enabled(v) => l.enabled = v,
            Target(t) => l.target = t,
            Domain(Some((binding, area))) => {
                let draw = model.live_draw()?;
                if draw.native()?.capture.spatial_binding() != binding
                    || (!l.recipe.seeds.is_empty() && l.binding.as_ref() != Some(&binding))
                {
                    return None;
                }
                l.binding = Some(binding);
                l.domain = Some(area);
            }
            Domain(None) => {
                l.domain = None;
                l.outsidedomain = false;
                if l.recipe.seeds.is_empty() {
                    l.binding = None;
                }
            }
            Outside(value) => l.outsidedomain = l.domain.is_some() && value,
            Polarity(v) => l.polarity = v,
            Strength(v) => l.strength = v,
            UseSwatch(v) => {
                l.recipe.color.swatch = v;
                l.recipe.color.enabled = true;
            }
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
                let mut preview = self
                    .preview
                    .clone()
                    .unwrap_or_else(|| s.view.preview.clone());
                preview.layer = l.id;
                preview.target = l.target;
                match a {
                    Preview(mode) => preview.view = mode,
                    Editor(Input::Edit(image_assist::Change::Opacity(v))) => preview.opacity = v,
                    _ => unreachable!(),
                }
                self.preview = Some(preview);
                self.refused_preview = false;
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
                | Action::Gain(_)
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
                    LiveAssistView::Combined => "Combined influence",
                    LiveAssistView::Layer => "Layer influence",
                    LiveAssistView::Selection => "Wand selection",
                    LiveAssistView::Edges => "Edges",
                };
                row.push(select(
                    format!("view.{v:?}"),
                    label.into(),
                    active_preview.view == v,
                    (image.is_some()
                        && !pending
                        && (v == LiveAssistView::Off || self.selected(p).is_some()))
                    .then_some(Action::Preview(v)),
                ))
            });
        let mut fields = column![
            crate::view::shared::card_section(
                "Workspace overlay",
                crate::view::shared::CardHeading::H3,
                column![
                    previews.wrap(),
                    text("Orange boosts · Blue suppresses · White shows edges or selection")
                        .size(12)
                        .style(crate::fluent_theme::text_secondary)
                ]
                .spacing(6)
            ),
            crate::view::shared::card_section_divider(),
            select(
                "add".into(),
                "Add layer".into(),
                false,
                (p.layers.len() < constraint_livedetectionpolicylayers().maximum_items)
                    .then_some(Action::Add)
            ),
            keyed_column(p.layers.iter().enumerate().map(|(i, l)| (
                l.id.value,
                select(
                    format!("layer.{}", l.id.value),
                    format!(
                        "{} · {}{}",
                        i + 1,
                        match l.polarity {
                            AssistPolarity::Amplify => "Boost",
                            AssistPolarity::Suppress => "Suppress",
                        },
                        if l.enabled { "" } else { " · disabled" }
                    ),
                    self.layer == Some(l.id.value),
                    Some(Action::Select(l.id.value))
                )
            ))),
            scalar(
                "live.assist.gain".into(),
                "Detection influence",
                p.gain,
                bounds(constraint_livedetectionpolicygain()),
                0.05,
                |g| Message::Assist(Action::Gain(g)),
                Message::Assist(Action::Editor(image_assist::Message::Finish))
            )
        ]
        .spacing(6);
        if p.layers.is_empty() {
            fields = fields.push(text("Add an assist layer, choose Boost or Suppress, then pick a color or enable an edge detector.")
                .size(12).style(crate::fluent_theme::text_secondary));
        }
        if let Some((i, l)) = self.selected(p) {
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
                for region in p.regions.iter().filter(|region| region.binding == binding) {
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
            let mut polarity = row![].spacing(4);
            for &v in ASSIST_POLARITY_VALUES {
                polarity = polarity.push(select(
                    format!("{id}.{v:?}"),
                    match v {
                        AssistPolarity::Amplify => "Boost",
                        AssistPolarity::Suppress => "Suppress",
                    }
                    .into(),
                    l.polarity == v,
                    Some(Action::Polarity(v)),
                ));
            }
            fields = fields
                .push(crate::view::shared::card_section_divider())
                .push(text("Layer effect and region").size(16))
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
                        ),
                        select(
                            format!("{id}.delete"),
                            "Delete".into(),
                            false,
                            Some(Action::Delete)
                        )
                    ]
                    .spacing(4)
                    .wrap(),
                )
                .push(text("Affect classes").size(14))
                .push(scopes.wrap())
                .push(text("Limit to region").size(14))
                .push(domain.wrap())
                .push(
                    row![
                        select(
                            format!("{id}.choose-region"),
                            "Pick region in image".into(),
                            self.choosing_region,
                            image.map(|_| Action::ChooseRegion)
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
                            l.domain.as_ref().map(|_| Action::Outside(true))
                        ),
                    ]
                    .spacing(4)
                    .wrap(),
                )
                .push(polarity.wrap())
                .push(scalar(
                    format!("{prefix}.strength"),
                    "Layer strength",
                    l.strength,
                    bounds(constraint_liveassistlayerstrength()),
                    0.01,
                    move |v| Message::AssistLayer(id, Action::Strength(v)),
                    Message::Assist(Action::Editor(image_assist::Message::Finish)),
                ));
            let editor = image_assist::Editor {
                id: prefix,
                recipe: &l.recipe,
                inverted: l.inverted,
                opacity: self.preview.as_ref().unwrap_or(&s.view.preview).opacity,
                opacity_bounds: constraint_liveassistpreviewopacity(),
                opacity_enabled: true,
                tool: self.tool,
                can_click: image.is_some() && !s.assistpending,
                can_redo: self.redo_seed(l).is_some(),
            };
            fields = fields
                .push(crate::view::shared::card_section_divider())
                .push(keyed_column([(
                    id,
                    editor
                        .view()
                        .map(move |m| Message::AssistLayer(id, Action::Editor(m))),
                )]));
            if let Some(click) = s
                .assistresult
                .as_ref()
                .filter(|c| c.request.layer == l.id && self.click.as_ref() == Some(&c.request))
            {
                if let Some(color) = &click.swatch {
                    fields = fields.push(select(
                        format!("{id}.usepick"),
                        format!(
                            "Use picked H {:.1}° · S {:.2} · V {:.2}",
                            color.hue, color.saturation, color.value
                        ),
                        false,
                        Some(Action::UseSwatch(color.clone())),
                    ));
                }
            }
        }
        if let Some(detail) = s
            .assistresult
            .as_ref()
            .filter(|r| self.click.as_ref() == Some(&r.request) && !r.detail.is_empty())
            .map(|r| r.detail.as_str())
        {
            fields = fields.push(status_text(detail));
        }
        if self.refused_preview {
            fields = fields.push(status_text(
                "The preview request was refused. Select a view to retry.",
            ));
        }
        if let Some(img) = &image {
            if !img.assistfailure.is_empty() {
                fields = fields.push(status_text(img.assistfailure.clone()));
            }
        } else {
            fields = fields.push(status_text(
                "Enable a model to preview assists and select pixels in the workspace",
            ));
        }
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
            Some(Result::Preview)
        ));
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
    }
}
