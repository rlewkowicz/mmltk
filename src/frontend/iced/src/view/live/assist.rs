use super::{
    Command, Message, Outcome,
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
            | Self::Polarity(_)
            | Self::Strength(_)
            | Self::UseSwatch(_)
            | Self::Editor(
                Input::Undo | Input::Redo | Input::Edit(Change::Recipe(_) | Change::Invert(_)),
            ) => owner.is_some_and(|id| policy.layers.iter().any(|layer| layer.id.value == id)),
            Self::Select(_)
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
    history: std::collections::BTreeMap<u32, LiveAssistLayer>,
    held: Option<u64>,
    click: Option<LiveAssistClick>,
    preview: Option<LiveAssistPreview>,
    sent_preview: Option<LiveAssistPreview>,
    refused_preview: bool,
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
        let draw = model.live_draw()?;
        let image = draw.held()?;
        let request = LivePreviewRequest {
            frame: image.frame.clone(),
            editrevision: state.policyrevision,
            preview: preview.clone(),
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
    }
    pub(super) fn captures(&self) -> bool {
        self.tool != ClickTool::Navigate
    }
    pub(super) fn sync(&mut self, model: &ApplicationModel) {
        let hold = model.live_snapshot.as_ref().map(|s| s.heldselection);
        if hold != self.held {
            self.held = hold;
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
    ) -> Option<Outcome> {
        if !g.sample.pressed || g.kind == crate::presentation_surface::SurfaceGestureKind::Cancel {
            self.pressed = false;
            return None;
        }
        if g.kind != crate::presentation_surface::SurfaceGestureKind::Pointer
            || std::mem::replace(&mut self.pressed, true)
        {
            return None;
        }
        let s = model.live_snapshot.as_ref()?;
        let image = draw.held()?;
        if !model.live_edit_dispatch_available() || !applied_view(image, s) || s.assistpending {
            return None;
        }
        let seed = match self.tool {
            ClickTool::Pick => None,
            ClickTool::Seed(op) => Some(op),
            ClickTool::Navigate => return None,
        };
        let (_, layer) = self.selected(p)?;
        if seed.is_some()
            && (!layer.recipe.connected
                || (!layer.recipe.color.enabled
                    && layer.recipe.edge.algorithm == AssistEdgeAlgorithm::Bypass)
                || layer.recipe.seeds.len()
                    >= constraint_imageassistrecipeseeds().maximum_items as usize)
        {
            return None;
        }
        let click = LiveAssistClick {
            frame: image.frame.clone(),
            layer: layer.id.clone(),
            policyversion: model.settings_snapshot.as_ref()?.livepolicyversion,
            editrevision: s.policyrevision,
            x: g.sample.content_x as u32,
            y: g.sample.content_y as u32,
            seed,
        };
        Some(Outcome::Command(Command::AssistClick(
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
            if p.layers.iter().any(|l| l.id.value == id) {
                self.layer = Some(id);
                self.tool = ClickTool::Navigate;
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
        if let Editor(Input::ClickTool(tool)) = a {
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
            if state.hold != LiveHoldPhase::Held {
                return None;
            }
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
                if l.recipe.seeds.is_empty() {
                    l.binding = None;
                }
            }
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
                if s.hold != LiveHoldPhase::Held {
                    return None;
                }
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
        let held = draw.and_then(LiveDraw::held);
        let paired = held.is_some_and(|image| applied_view(image, s));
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
        let mut fields = column![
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
                        "{} · Layer {} · {:?}{}",
                        i + 1,
                        l.id.value,
                        l.polarity,
                        if l.enabled { "" } else { " · disabled" }
                    ),
                    self.layer == Some(l.id.value),
                    Some(Action::Select(l.id.value))
                )
            ))),
            scalar(
                "live.assist.gain".into(),
                "Overall gain",
                p.gain,
                bounds(constraint_livedetectionpolicygain()),
                0.05,
                |g| Message::Assist(Action::Gain(g)),
                Message::Assist(Action::Editor(image_assist::Message::Finish))
            )
        ]
        .spacing(6);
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
                    format!("{v:?}"),
                    l.polarity == v,
                    Some(Action::Polarity(v)),
                ));
            }
            fields = fields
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
                .push(text("Class scope"))
                .push(scopes.wrap())
                .push(text("Spatial domain"))
                .push(domain.wrap())
                .push(polarity.wrap())
                .push(scalar(
                    format!("{prefix}.strength"),
                    "Strength",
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
                opacity_enabled: s.hold == LiveHoldPhase::Held,
                tool: self.tool,
                can_click: paired && !pending && !s.assistpending,
                can_redo: self.redo_seed(l).is_some(),
            };
            fields = fields.push(keyed_column([(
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
            let mut previews = row![].spacing(4);
            for &v in LIVE_ASSIST_VIEW_VALUES
                .iter()
                .filter(|v| **v != LiveAssistView::Off)
            {
                previews = previews.push(select(
                    format!("view.{v:?}"),
                    format!("{v:?}"),
                    s.view.preview.view == v,
                    held.as_ref()
                        .filter(|_| !pending)
                        .map(|_| Action::Preview(v)),
                ));
            }
            fields = fields.push(text("Preview")).push(previews.wrap());
        }
        fields = fields.push(select(
            "view.Off".into(),
            "Off".into(),
            s.view.preview.view == LiveAssistView::Off,
            held.as_ref()
                .filter(|_| !pending)
                .map(|_| Action::Preview(LiveAssistView::Off)),
        ));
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
        if let Some(img) = &held {
            fields = fields.push(status_text(format!(
                "Drawn preview {:?} · {}",
                img.view.preview.view,
                if img.previewapplied {
                    "applied"
                } else {
                    "clean or unavailable"
                }
            )));
            if !img.assistfailure.is_empty() {
                fields = fields.push(status_text(img.assistfailure.clone()));
            }
        } else {
            fields=fields.push(status_text("Hold an analyzed frame to pick clean pixels, seed a selection or inspect its preview"));
        }
        fields
            .push(
                row![
                    select(
                        "apply".into(),
                        "Apply to future frames".into(),
                        false,
                        dirty.then_some(Action::Apply)
                    ),
                    select(
                        "cancel".into(),
                        "Cancel assist changes".into(),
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
    }
}
