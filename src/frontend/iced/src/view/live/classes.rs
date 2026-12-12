use super::Message;
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{
    controls::{choice, grid, summary_detail},
    image_assist::{bounds, scalar},
};
use crate::view_model::ApplicationModel;
use iced::widget::{column, row, text};
use std::collections::VecDeque;

pub(super) use crate::generated::LiveClassEditOrLiveRegionEditOrLiveLayerEditOrLiveSeedEditOrLiveGainEditOrLivePolicyResetOrLiveCropRuleEditVariant as Mutation;

#[derive(Debug, Clone)]
pub enum Edit {
    Class(LiveClassKey, Option<f32>, LiveEditDelivery),
    Maximum(LiveClassKey, u32, f32),
    MaskOrder(LiveClassKey, u32, f32),
    ReleaseClass(LiveClassKey),
    FirstRegionPreview(LiveRegionEdit),
    AbortRegion(u32),
    Mutation(Mutation, LiveEditDelivery),
    Apply,
    Cancel,
    Retry,
}

struct Queued {
    mutation: Mutation,
    delivery: LiveEditDelivery,
    committed: Option<LiveDetectionPolicy>,
    begins_region: bool,
}
struct AdmittedClick {
    correlation: u64,
    admission: Option<u64>,
    request: LiveAssistClick,
}
#[derive(Default)]
pub(super) struct Draft {
    authored: Option<LiveDetectionPolicy>,
    queue: VecDeque<Queued>,
    sent: Option<u64>,
    awaiting: Option<LiveDetectionPolicy>,
    refused: bool,
    disconnected: bool,
    version: Option<u64>,
    click: Option<AdmittedClick>,
    dragging_class: Option<LiveClassKey>,
    region_inherits_preview: bool,
    last_assist_slider: Option<super::assist::Slider>,
    debounce_generation: u64,
    debounce_pending: bool,
}

fn list<T: Clone>(
    items: &mut Vec<T>,
    operation: LiveListOperation,
    index: u16,
    destination: u16,
    value: &Option<T>,
) -> bool {
    let i = usize::from(index);
    let d = usize::from(destination);
    match operation {
        LiveListOperation::Insert if i <= items.len() && value.is_some() => {
            items.insert(i, value.as_ref().unwrap().clone())
        }
        LiveListOperation::Replace if i < items.len() && value.is_some() => {
            items[i] = value.as_ref().unwrap().clone()
        }
        LiveListOperation::Remove if i < items.len() => {
            items.remove(i);
        }
        LiveListOperation::Move if i < items.len() && d < items.len() => {
            let v = items.remove(i);
            items.insert(d, v);
        }
        LiveListOperation::Reset => items.clear(),
        _ => return false,
    }
    true
}
fn reflect_edit(policy: &mut LiveDetectionPolicy, mutation: &Mutation) -> bool {
    match mutation {
        Mutation::LiveCropRuleEdit(e) => {
            let index = usize::from(e.index);
            if index >= constraint_livedetectionpolicycrops().maximum_items as usize {
                return false;
            }
            if policy.crops.len() <= index {
                let Ok(default) = default_livecroprule() else {
                    return false;
                };
                policy.crops.resize(index + 1, default);
            }
            policy.crops[index] = e.value.clone();
            let Ok(default) = default_livecroprule() else {
                return false;
            };
            while policy.crops.last() == Some(&default) {
                policy.crops.pop();
            }
            true
        }
        Mutation::LiveClassEdit(e) => list(
            &mut policy.classes,
            e.operation,
            e.index,
            e.destination,
            &e.value,
        ),
        Mutation::LiveRegionEdit(e) => list(
            &mut policy.regions,
            e.operation,
            e.index,
            e.destination,
            &e.value,
        ),
        Mutation::LiveLayerEdit(e) => list(
            &mut policy.layers,
            e.operation,
            e.index,
            e.destination,
            &e.value,
        ),
        Mutation::LiveGainEdit(e) => {
            policy.gain = e.gain;
            true
        }
        Mutation::LiveSeedEdit(e) => policy
            .layers
            .iter_mut()
            .find(|l| l.id == e.layer)
            .is_some_and(|l| {
                list(
                    &mut l.recipe.seeds,
                    e.operation,
                    e.index,
                    e.destination,
                    &e.value,
                )
            }),
        Mutation::LivePolicyReset(_) => false,
    }
}
fn replaces(a: &Mutation, b: &Mutation) -> bool {
    match (a, b) {
        (Mutation::LiveClassEdit(a), Mutation::LiveClassEdit(b)) => {
            matches!(
                a.operation,
                LiveListOperation::Insert | LiveListOperation::Replace
            ) && b.operation == LiveListOperation::Replace
                && a.index == b.index
        }
        (Mutation::LiveRegionEdit(a), Mutation::LiveRegionEdit(b)) => {
            a.operation == LiveListOperation::Replace
                && a.operation == b.operation
                && a.index == b.index
        }
        _ => false,
    }
}
impl Draft {
    pub(super) fn policy<'a>(&'a self, live: &'a LiveViewState) -> &'a LiveDetectionPolicy {
        self.authored.as_ref().unwrap_or(&live.policy)
    }
    pub(super) fn pending(&self) -> bool {
        self.click.is_some() || !self.queue.is_empty() || self.awaiting.is_some()
    }
    pub(super) fn active(&self) -> bool {
        self.authored.is_some()
    }
    pub(super) fn accepts_edits(&self) -> bool {
        !self.disconnected && !self.refused
    }
    fn has_open_preview(&self) -> bool {
        self.queue
            .back()
            .map_or(self.active() && self.awaiting.is_none(), |q| {
                q.delivery == LiveEditDelivery::Preview
            })
    }
    fn abort_region(&mut self, id: u32, installed: &LiveDetectionPolicy) {
        if self.disconnected || self.authored.is_none() {
            return;
        }
        // A sent or refused head belongs to its correlation or explicit Retry.
        let protected = usize::from(self.sent.is_some() || self.refused);
        let mut entirely_unsent = false;
        while self.queue.len() > protected
            && self.queue.back().is_some_and(|q| {
                q.delivery == LiveEditDelivery::Preview
                    && matches!(&q.mutation, Mutation::LiveRegionEdit(r)
                if r.value.as_ref().is_some_and(|r| r.id.value == id))
            })
        {
            if self.queue.pop_back().unwrap().begins_region {
                entirely_unsent = true;
                break;
            }
        }
        let released = self
            .queue
            .iter()
            .rev()
            .find_map(|q| q.committed.as_ref())
            .or(self.awaiting.as_ref())
            .unwrap_or(installed);
        let draft = self.authored.as_mut().unwrap();
        let Some(index) = draft.regions.iter().position(|r| r.id.value == id) else {
            return;
        };
        let original = released.regions.iter().find(|r| r.id.value == id).cloned();
        let undo = Mutation::LiveRegionEdit(LiveRegionEdit {
            operation: if original.is_some() {
                LiveListOperation::Replace
            } else {
                LiveListOperation::Remove
            },
            index: index as u16,
            destination: 0,
            value: original,
        });
        reflect_edit(draft, &undo);
        let keep_preview = self.region_inherits_preview || &*draft != released;
        if entirely_unsent {
            if !keep_preview && self.queue.is_empty() && self.awaiting.is_none() {
                self.authored = None;
            }
        } else {
            // Native Cancel returns the entire preview to installed Settings. An
            // earlier open preview needs just this region's inverse mutation.
            let (mutation, delivery) = if keep_preview {
                (undo, LiveEditDelivery::Preview)
            } else {
                (
                    Mutation::LivePolicyReset(LivePolicyReset {}),
                    LiveEditDelivery::Cancel,
                )
            };
            self.queue.push_back(Queued {
                mutation,
                delivery,
                committed: None,
                begins_region: false,
            });
        }
    }
    pub(super) fn queue(&mut self, edit: Edit, installed: &LiveDetectionPolicy) -> Option<u64> {
        self.queue_with_slider(edit, installed, None)
    }
    fn queue_apply(&mut self) {
        if let Some(draft) = &self.authored {
            self.queue.push_back(Queued {
                mutation: Mutation::LivePolicyReset(LivePolicyReset {}),
                delivery: LiveEditDelivery::Apply,
                committed: Some(draft.clone()),
                begins_region: false,
            });
            self.debounce_pending = false;
        }
    }
    pub(super) fn finish_class_drag(&mut self) -> bool {
        if self.dragging_class.take().is_none() {
            return false;
        }
        self.queue_apply();
        true
    }
    pub(super) fn end_assist_slider(&mut self) {
        self.last_assist_slider = None;
    }
    pub(super) fn queue_with_slider(
        &mut self,
        edit: Edit,
        installed: &LiveDetectionPolicy,
        assist_slider: Option<super::assist::Slider>,
    ) -> Option<u64> {
        let continuous = assist_slider.is_some()
            || matches!(&edit, Edit::Class(_, Some(_), LiveEditDelivery::Preview));
        let prior_slider = self.last_assist_slider.take();
        if let Edit::AbortRegion(id) = edit {
            self.abort_region(id, installed);
            self.debounce_pending = false;
            return None;
        }
        if let Edit::ReleaseClass(key) = &edit {
            if self.dragging_class.as_ref() == Some(key) {
                self.finish_class_drag();
            }
            return None;
        }
        if matches!(edit, Edit::Apply) {
            if self.accepts_edits() {
                self.dragging_class = None;
                self.queue_apply();
            }
            return None;
        }
        if matches!(edit, Edit::Retry) {
            if !self.disconnected {
                self.refused = false;
            }
            self.debounce_pending = false;
            return None;
        }
        if matches!(edit, Edit::Cancel) {
            self.dragging_class = None;
            if self.refused || self.disconnected {
                self.queue.clear();
                self.refused = false;
                self.disconnected = false;
                self.awaiting = None;
            } else {
                // Cancel discards uncommitted previews. Earlier releases and a
                // request already handed to native still own their settlements.
                let released = self
                    .queue
                    .iter()
                    .rposition(|q| q.committed.is_some())
                    .map_or(0, |i| i + 1);
                self.queue
                    .truncate(released.max(usize::from(self.sent.is_some())));
            }
        }
        if !self.accepts_edits() {
            return None;
        }
        let mut begins_region = matches!(edit, Edit::FirstRegionPreview(_));
        if begins_region {
            self.region_inherits_preview = self.has_open_preview();
        }
        let draft = self.authored.get_or_insert_with(|| installed.clone());
        let mask_order = matches!(&edit, Edit::MaskOrder(..));
        let edit = match edit {
            Edit::Maximum(key, value, global) | Edit::MaskOrder(key, value, global) => {
                let index = draft.classes.iter().position(|row| row.key == key);
                let mut override_value =
                    index.map(|i| draft.classes[i].clone()).unwrap_or_else(|| {
                        let mut value = default_liveclassoverride().expect("native class override");
                        value.key = key;
                        value.threshold = global;
                        value
                    });
                if mask_order {
                    override_value.maskorder = value;
                } else {
                    override_value.maximumdetections = value;
                }
                Edit::Mutation(
                    Mutation::LiveClassEdit(LiveClassEdit {
                        operation: if index.is_some() {
                            LiveListOperation::Replace
                        } else {
                            LiveListOperation::Insert
                        },
                        index: index.unwrap_or(draft.classes.len()) as u16,
                        destination: 0,
                        value: Some(override_value),
                    }),
                    LiveEditDelivery::Commit,
                )
            }
            Edit::FirstRegionPreview(edit) => {
                Edit::Mutation(Mutation::LiveRegionEdit(edit), LiveEditDelivery::Preview)
            }
            Edit::Class(key, threshold, delivery) => {
                self.dragging_class = (delivery == LiveEditDelivery::Preview).then(|| key.clone());
                let index = draft.classes.iter().position(|row| row.key == key);
                let (operation, value) = if let Some(threshold) = threshold {
                    let mut row = index.map(|i| draft.classes[i].clone()).unwrap_or_else(|| {
                        default_liveclassoverride().expect("native class override")
                    });
                    row.key = key;
                    row.threshold = threshold;
                    (
                        if index.is_some() {
                            LiveListOperation::Replace
                        } else {
                            LiveListOperation::Insert
                        },
                        Some(row),
                    )
                } else {
                    if index.is_none() {
                        return None;
                    }
                    (LiveListOperation::Remove, None)
                };
                Edit::Mutation(
                    Mutation::LiveClassEdit(LiveClassEdit {
                        operation,
                        index: index.unwrap_or(draft.classes.len()) as u16,
                        destination: 0,
                        value,
                    }),
                    delivery,
                )
            }
            other => other,
        };
        let (mut mutation, delivery) = match edit {
            Edit::Mutation(m, d) => {
                if !reflect_edit(draft, &m) {
                    return None;
                }
                (m, d)
            }
            Edit::Cancel => {
                let released = self
                    .queue
                    .back()
                    .and_then(|q| q.committed.as_ref())
                    .or(self.awaiting.as_ref())
                    .unwrap_or(installed);
                draft.clone_from(released);
                (
                    Mutation::LivePolicyReset(LivePolicyReset {}),
                    LiveEditDelivery::Cancel,
                )
            }
            Edit::Apply
            | Edit::Retry
            | Edit::Class(..)
            | Edit::Maximum(..)
            | Edit::MaskOrder(..)
            | Edit::ReleaseClass(_)
            | Edit::FirstRegionPreview(_)
            | Edit::AbortRegion(_) => unreachable!(),
        };
        let same_slider = assist_slider.is_some() && assist_slider == prior_slider;
        if !begins_region
            && delivery == LiveEditDelivery::Preview
            && self.queue.len() > usize::from(self.sent.is_some())
            && self.queue.back().is_some_and(|q| {
                q.delivery == delivery && (same_slider || replaces(&q.mutation, &mutation))
            })
        {
            let previous = self.queue.pop_back().unwrap();
            begins_region |= previous.begins_region;
            // A not-yet-sent first override must remain an insertion while
            // adopting the latest value from the gesture.
            if let (Mutation::LiveClassEdit(prior), Mutation::LiveClassEdit(current)) =
                (&previous.mutation, &mut mutation)
            {
                current.operation = prior.operation;
            }
        }
        self.queue.push_back(Queued {
            mutation,
            delivery,
            begins_region,
            committed: matches!(delivery, LiveEditDelivery::Commit | LiveEditDelivery::Apply)
                .then(|| draft.clone()),
        });
        self.last_assist_slider = assist_slider;
        self.debounce_pending = continuous;
        if continuous {
            self.debounce_generation = self.debounce_generation.wrapping_add(1).max(1);
            Some(self.debounce_generation)
        } else {
            None
        }
    }
    pub(super) fn pending_generation(&self) -> Option<u64> {
        self.debounce_pending.then_some(self.debounce_generation)
    }
    pub(super) fn debounce_elapsed(&mut self, generation: u64) -> bool {
        if self.debounce_pending && self.debounce_generation == generation {
            self.debounce_pending = false;
            true
        } else {
            false
        }
    }
    pub(super) fn flush_debounce(&mut self) {
        self.debounce_pending = false;
    }
    pub(super) fn next(&self, model: &ApplicationModel) -> Option<LivePolicyEdit> {
        if self.debounce_pending
            || self.click.is_some()
            || !model.live_edit_dispatch_available()
            || self.refused
            || self.disconnected
            || self.sent.is_some()
            || self.awaiting.is_some()
        {
            return None;
        }
        let q = self.queue.front()?;
        Some(LivePolicyEdit {
            version: model.settings_snapshot.as_ref()?.livepolicyversion,
            delivery: q.delivery,
            mutation: q.mutation.clone(),
        })
    }
    pub(super) fn sent(&mut self, id: Option<u64>) {
        self.sent = id;
        self.refused = id.is_none();
        if self.refused {
            self.finish_class_drag();
        }
    }
    pub(super) fn settle(&mut self, id: u64, ok: bool) {
        if self.sent != Some(id) {
            return;
        }
        self.sent = None;
        if !ok {
            self.refused = true;
            self.finish_class_drag();
            return;
        }
        if let Some(q) = self.queue.pop_front() {
            self.awaiting = q.committed;
            if q.delivery == LiveEditDelivery::Cancel && self.queue.is_empty() {
                self.authored = None;
            }
        }
    }
    pub(super) fn reconnect(&mut self) {
        self.debounce_pending = false;
        self.end_assist_slider();
        self.queue.clear();
        self.awaiting = None;
        self.sent = None;
        self.refused = false;
        self.disconnected = self.authored.is_some();
        self.click = None;
        self.version = None;
        self.dragging_class = None;
    }
    pub(super) fn click_pending(&self) -> bool {
        self.click.is_some()
    }
    pub(super) fn click_current(&self, model: &ApplicationModel) -> bool {
        self.click.as_ref().is_some_and(|click| {
            model
                .live_snapshot
                .as_ref()
                .is_some_and(|s| s.heldselection == click.request.heldselection)
                && model
                    .settings_snapshot
                    .as_ref()
                    .is_some_and(|s| s.livepolicyversion == click.request.policyversion)
        })
    }
    pub(super) fn admit_click(&mut self, correlation: u64, request: LiveAssistClick) {
        debug_assert!(self.click.is_none());
        self.click = Some(AdmittedClick {
            correlation,
            request,
            admission: None,
        });
    }
    pub(super) fn click_reply(&mut self, id: u64, admission: Option<u64>) {
        let Some(click) = self.click.as_mut().filter(|c| c.correlation == id) else {
            return;
        };
        if admission.is_some() {
            click.admission = admission;
        } else {
            self.click = None;
        }
    }

    /// A confirmed pick or seed was already applied natively. Its matching receipt
    /// updates the displayed draft once and never generates another mutation.
    pub(super) fn sync(&mut self, model: &ApplicationModel) -> Option<u32> {
        let Some(settings) = &model.settings_snapshot else {
            return None;
        };
        let installed = &settings.settingsstate.workflows.live.policy;
        let committed = self.awaiting.as_ref() == Some(installed);
        let publishing = self.sent.is_some()
            && self
                .queue
                .front()
                .is_some_and(|q| q.committed.as_ref() == Some(installed));
        if self
            .version
            .is_some_and(|v| v != settings.livepolicyversion)
            && self.authored.is_some()
            && !committed
            && !publishing
        {
            self.reconnect();
        }
        self.version = Some(settings.livepolicyversion);
        if committed {
            self.awaiting = None;
            if self.queue.is_empty() && self.authored.as_ref() == Some(installed) {
                self.authored = None;
            }
        }
        if self.disconnected && self.authored.as_ref() == Some(installed) {
            self.authored = None;
            self.disconnected = false;
        }
        let click = self.click.as_ref()?;
        let live = model.live_snapshot.as_ref()?;
        if live.heldselection != click.request.heldselection {
            self.click = None;
            return None;
        }
        let admission = click.admission?;
        let result = live.assistresult.as_ref().filter(|r| {
            r.request == click.request && live.revision > admission && !live.assistpending
        });
        let Some(result) = result else {
            // Stop, restart and crop changes can retire the native pick without
            // retaining its result. A newer idle snapshot is its settlement.
            if live.revision > admission && !live.assistpending {
                self.click = None;
            }
            return None;
        };
        let request = self.click.take().unwrap().request;
        if (!result.eligible && result.swatch.is_none()) || self.disconnected {
            return None;
        }
        let draft = self.authored.get_or_insert_with(|| installed.clone());
        let Some(layer) = draft.layers.iter_mut().find(|l| l.id == request.layer) else {
            return None;
        };
        if let Some(color) = &result.swatch {
            layer.recipe.color.swatch = color.clone();
            layer.recipe.color.enabled = true;
        } else if let Some(operation) = request.seed {
            layer.binding = Some(request.binding);
            layer.recipe.seeds.push(AssistSeed {
                operation,
                x: request.x,
                y: request.y,
                shape: request.shape,
            });
        }
        Some(layer.id.value)
    }
    pub(super) fn recovery(&self) -> Element<'static, Message> {
        if self.disconnected || self.refused {
            column![text(if self.disconnected {"The connection changed. The draft is retained for inspection. Cancel to return to the installed policy."}else{"Policy delivery failed. Retry this edit or cancel the draft."}),row![choice("live.policy.retry".into(),"Retry",false,(!self.disconnected).then_some(Message::Policy(Edit::Retry))),choice("live.policy.cancel".into(),"Cancel draft",false,Some(Message::Policy(Edit::Cancel)))].spacing(4)].into()
        } else {
            column![].into()
        }
    }
}

pub(crate) fn decision(d: &LiveDecision) -> String {
    format!(
        "Model confidence {:.3} · threshold {:.3}",
        d.raw, d.threshold
    )
}

pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    policy: &'a LiveDetectionPolicy,
    global: f32,
    editable: bool,
    selection: Option<&LiveCatalogCursor>,
    open: bool,
    image: Option<&LiveImageMetadata>,
) -> Element<'a, Message> {
    if model.live_catalog_rows.is_empty() {
        return text("Enable a model to load its class catalog").into();
    }
    let mut summaries = grid(220.0, 3);
    let mut editor = None;
    let admitted = image.map(|image| {
        let mut counts = vec![0usize; model.live_catalog_rows.len()];
        for decision in image.decisions.iter().filter(|decision| decision.display) {
            if let Some(count) = counts.get_mut(decision.classreference as usize) {
                *count += 1;
            }
        }
        counts
    });
    for (index, page) in model.live_catalog_rows.iter().enumerate() {
        let reference = page.cursor.row;
        let prefix = format!("live.class.{}.{reference}", page.cursor.revision);
        let selected = selection == Some(&page.cursor);
        let active = selected && open;
        let rule = page
            .key
            .as_ref()
            .and_then(|key| policy.classes.iter().find(|rule| rule.key == *key));
        let name = page.key.as_ref().map(|key| key.name.value.as_str());
        let heading = row![]
            .spacing(6)
            .push(page.color.as_ref().map(|color| {
                text("●").color(crate::presentation_surface::labels::class_color(color))
            }))
            .push(text(name.map_or_else(
                || format!("Raw output slot {reference}"),
                str::to_owned,
            )));
        let mut summary = column![heading].spacing(2);
        if name.is_some() {
            summary = summary.push(
                text(format!(
                    "{} {:.2}",
                    if rule.is_some() {
                        "Override"
                    } else {
                        "Global confidence"
                    },
                    rule.map_or(global, |rule| rule.threshold)
                ))
                .size(12),
            );
        }
        if let Some(count) = admitted
            .as_ref()
            .and_then(|counts| counts.get(reference as usize))
        {
            summary = summary.push(text(format!("{count} pass display rules")).size(12));
        }
        summaries = summaries.push(crate::view::shared::controls::selected_cell(
            prefix.clone(),
            summary,
            active,
            Some(Message::ClassSummary(page.cursor.clone())),
        ));
        if selected {
            let body = match &page.key {
                Some(key) => class_editor(key, &prefix, policy, rule, global, editable),
                None => text(format!("Raw output slot {reference}")).into(),
            };
            editor = Some((index, format!("{prefix}.editor"), body));
        }
    }
    summary_detail(summaries, open, editor)
}

fn class_editor<'a>(
    key: &'a LiveClassKey,
    prefix: &str,
    policy: &LiveDetectionPolicy,
    entry: Option<&LiveClassOverride>,
    global: f32,
    editable: bool,
) -> Element<'a, Message> {
    let threshold = entry.map_or(global, |rule| rule.threshold);
    let change =
        move |value, delivery| Message::Policy(Edit::Class(key.clone(), Some(value), delivery));
    let can_override = editable
        && (entry.is_some()
            || policy.classes.len() < constraint_livedetectionpolicyclasses().maximum_items);
    let confidence = if editable {
        scalar(
            format!("{prefix}.threshold"),
            "Confidence",
            threshold,
            bounds(constraint_liveclassoverridethreshold()),
            0.01,
            move |value| change(value, LiveEditDelivery::Preview),
            Message::Policy(Edit::ReleaseClass(key.clone())),
        )
    } else {
        text(format!("Confidence {threshold:.2}")).into()
    };
    let reset = if entry.is_some() {
        choice(
            format!("{prefix}.reset"),
            "Reset class overrides",
            false,
            editable
                .then(|| Message::Policy(Edit::Class(key.clone(), None, LiveEditDelivery::Commit))),
        )
    } else {
        choice(
            format!("{prefix}.override"),
            format!("Override {global:.2}"),
            false,
            can_override.then(|| change(global, LiveEditDelivery::Commit)),
        )
    };
    let maximum = entry.map_or(0, |rule| rule.maximumdetections);
    let order = entry.map_or(0, |rule| rule.maskorder);
    let front = policy
        .classes
        .iter()
        .map(|rule| rule.maskorder)
        .max()
        .unwrap_or(0);
    let change_maximum = move |value| Message::Policy(Edit::Maximum(key.clone(), value, global));
    let limits = grid(186.0, 2).push(confidence).push(
        column![
            text("Maximum detections · 0 = unlimited").size(12),
            iced_aw::number_input(&maximum, 0..=u32::MAX, change_maximum)
                .id(format!("{prefix}.maximum"))
                .ignore_scroll(true)
                .on_input_maybe(editable.then_some(change_maximum)),
        ]
        .spacing(4),
    );
    let stack = if order == 0 {
        "Mask stacking · Back".to_owned()
    } else {
        format!("Mask stacking · Layer {order}")
    };
    let actions = grid(155.0, 4).extend([
        choice(
            format!("{prefix}.front"),
            "Bring to front",
            false,
            (can_override && (order == 0 || order < front) && front < u32::MAX)
                .then(|| Message::Policy(Edit::MaskOrder(key.clone(), front + 1, global))),
        ),
        choice(
            format!("{prefix}.back"),
            "Send to back",
            false,
            (can_override && order != 0)
                .then(|| Message::Policy(Edit::MaskOrder(key.clone(), 0, global))),
        ),
        reset,
        choice(
            format!("{prefix}.assist"),
            "Add assist layer",
            false,
            (editable
                && policy.layers.len() < constraint_livedetectionpolicylayers().maximum_items)
                .then(|| Message::Assist(super::assist::Action::AddFor(key.clone()))),
        ),
    ]);
    crate::view::shared::card(
        &key.name.value,
        if entry.is_some() {
            "Class override"
        } else {
            "Inherits global confidence"
        },
        column![limits, text(stack).size(12), actions].spacing(6),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    fn policy_model() -> (ApplicationModel, LiveDetectionPolicy) {
        let model = crate::view_model::test_support::bootstrapped();
        let installed = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
        (model, installed)
    }

    #[test]
    fn class_limit_and_confidence_edits_preserve_each_other() {
        let (model, installed) = policy_model();
        let mut draft = Draft::default();
        let key = LiveClassKey {
            catalog: 22,
            name: ClassName {
                value: "scope".into(),
            },
        };
        draft.queue(Edit::Maximum(key.clone(), 1, 0.25), &installed);
        draft.queue(
            Edit::Class(key.clone(), Some(0.6), LiveEditDelivery::Commit),
            &installed,
        );
        let row = &draft.authored.as_ref().unwrap().classes[0];
        assert_eq!(row.maximumdetections, 1);
        assert_eq!(row.threshold, 0.6);
        draft.queue(Edit::MaskOrder(key.clone(), 2, 0.25), &installed);
        let row = &draft.authored.as_ref().unwrap().classes[0];
        assert_eq!(row.maskorder, 2);
        assert_eq!(row.maximumdetections, 1);
        assert_eq!(row.threshold, 0.6);
        draft.queue(Edit::Maximum(key.clone(), 0, 0.25), &installed);
        let row = &draft.authored.as_ref().unwrap().classes[0];
        assert_eq!(row.maximumdetections, 0);
        assert_eq!(row.threshold, 0.6);
        assert_eq!(row.maskorder, 2);
        draft.queue(Edit::MaskOrder(key, 0, 0.25), &installed);
        let row = &draft.authored.as_ref().unwrap().classes[0];
        assert_eq!(row.maskorder, 0);
        assert_eq!(row.threshold, 0.6);
        assert!(draft.next(&model).is_some());
    }

    #[test]
    fn class_gesture_keeps_the_latest_value_and_waits_for_commit_settings() {
        let (mut model, installed) = policy_model();
        let mut draft = Draft::default();
        let mut row = default_liveclassoverride().unwrap();
        row.key.catalog = 22;
        row.key.name.value = "tool".to_owned();
        for threshold in [0.4, 0.5, 0.7] {
            row.threshold = threshold;
            draft.queue(
                Edit::Class(row.key.clone(), Some(threshold), LiveEditDelivery::Preview),
                &installed,
            );
        }
        draft.queue(Edit::ReleaseClass(row.key.clone()), &installed);
        let expected = draft.authored.clone().unwrap();
        assert_eq!(expected.classes.len(), 1);
        assert_eq!(expected.classes[0].threshold, 0.7);
        for (id, delivery) in [
            (10, LiveEditDelivery::Preview),
            (12, LiveEditDelivery::Apply),
        ] {
            assert_eq!(draft.next(&model).unwrap().delivery, delivery);
            draft.sent(Some(id));
            draft.settle(id - 1, true);
            assert!(draft.next(&model).is_none());
            draft.settle(id, true);
        }
        assert!(draft.pending());
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        snapshot.settingsstate.workflows.live.policy = expected;
        snapshot.livepolicyversion += 1;
        draft.sync(&model);
        assert!(!draft.pending() && !draft.active());
    }

    #[test]
    fn confidence_debounce_retains_latest_value_across_inflight_replies() {
        let (model, installed) = policy_model();
        let mut draft = Draft::default();
        let key = default_liveclassoverride().unwrap().key;
        let change = |value| Edit::Class(key.clone(), Some(value), LiveEditDelivery::Preview);
        let first = draft.queue(change(0.4), &installed).unwrap();
        let latest = draft.queue(change(0.5), &installed).unwrap();
        assert!(!draft.debounce_elapsed(first));
        assert!(draft.next(&model).is_none());
        assert!(draft.debounce_elapsed(latest));
        let Mutation::LiveClassEdit(edit) = draft.next(&model).unwrap().mutation else {
            panic!()
        };
        assert_eq!(edit.operation, LiveListOperation::Insert);
        assert_eq!(edit.value.unwrap().threshold, 0.5);
        draft.sent(Some(1));
        let pending = draft.queue(change(0.6), &installed).unwrap();
        draft.settle(1, true);
        assert!(draft.next(&model).is_none());
        assert!(draft.debounce_elapsed(pending));
        draft.sent(Some(2));
        let final_edit = draft.queue(change(0.7), &installed).unwrap();
        assert!(draft.debounce_elapsed(final_edit));
        assert!(draft.next(&model).is_none());
        draft.settle(2, true);
        let Mutation::LiveClassEdit(edit) = draft.next(&model).unwrap().mutation else {
            panic!()
        };
        assert_eq!(edit.operation, LiveListOperation::Replace);
        assert_eq!(edit.value.unwrap().threshold, 0.7);
        draft.sent(Some(3));
        draft.settle(3, true);
        assert!(!draft.debounce_elapsed(final_edit));
        assert!(draft.next(&model).is_none());
        let stale = draft.queue(change(0.8), &installed).unwrap();
        draft.reconnect();
        assert!(!draft.debounce_elapsed(stale));
    }

    #[test]
    fn refusal_keeps_the_edit_and_bootstrap_never_replays_it() {
        let model = crate::view_model::test_support::bootstrapped();
        let installed = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy;
        let edit = Edit::Mutation(
            Mutation::LiveGainEdit(LiveGainEdit {
                gain: installed.gain + 1.0,
            }),
            LiveEditDelivery::Preview,
        );
        let mut draft = Draft::default();
        draft.queue(edit, installed);
        draft.sent(None);
        assert!(draft.active() && draft.next(&model).is_none());
        draft.queue(Edit::Retry, installed);
        assert!(draft.next(&model).is_some());
        draft.reconnect();
        draft.sync(&model);
        assert!(draft.active() && draft.next(&model).is_none());
        draft.queue(Edit::Cancel, installed);
        assert_eq!(
            draft.next(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
    }

    #[test]
    fn cancel_keeps_earlier_releases_and_their_settings_publication() {
        for delivery in [LiveEditDelivery::Commit, LiveEditDelivery::Apply] {
            for sent_before_cancel in [false, true] {
                for settings_first in [false, true] {
                    let (mut model, installed) = policy_model();
                    let mut draft = Draft::default();
                    draft.sync(&model);
                    let gain = |gain, delivery| {
                        Edit::Mutation(Mutation::LiveGainEdit(LiveGainEdit { gain }), delivery)
                    };
                    if delivery == LiveEditDelivery::Apply {
                        draft.queue(gain(3.0, LiveEditDelivery::Preview), &installed);
                        draft.sent(Some(1));
                        draft.settle(1, true);
                        draft.queue(Edit::Apply, &installed);
                    } else {
                        draft.queue(gain(3.0, delivery), &installed);
                    }
                    let released = draft.authored.clone().unwrap();
                    if sent_before_cancel {
                        draft.sent(Some(2));
                    }
                    draft.queue(gain(4.0, LiveEditDelivery::Preview), &installed);
                    draft.queue(Edit::Cancel, &installed);
                    assert_eq!(draft.authored.as_ref(), Some(&released));
                    if !sent_before_cancel {
                        assert_eq!(draft.next(&model).unwrap().delivery, delivery);
                        draft.sent(Some(2));
                    }
                    if !settings_first {
                        draft.settle(2, true);
                        assert!(draft.next(&model).is_none());
                        // Cancelling while the expected publication is outstanding
                        // also retains that exact release.
                        draft.queue(Edit::Cancel, &installed);
                        assert_eq!(draft.authored.as_ref(), Some(&released));
                    }
                    let settings = model.settings_snapshot.as_mut().unwrap();
                    settings.livepolicyversion += 1;
                    settings.settingsstate.workflows.live.policy = released;
                    draft.sync(&model);
                    if settings_first {
                        assert!(draft.next(&model).is_none());
                        draft.settle(2, true);
                        draft.sync(&model);
                    }
                    assert_eq!(
                        draft.next(&model).unwrap().delivery,
                        LiveEditDelivery::Cancel
                    );
                    draft.sent(Some(3));
                    draft.settle(3, true);
                    assert!(!draft.active() && !draft.pending());
                }
            }
        }
    }

    #[test]
    fn aborting_a_region_respects_policy_publication_and_other_open_previews() {
        let (mut model, installed) = policy_model();
        let mut region = default_livepolicyregion().unwrap();
        region.id.value = 8;
        let insert = LiveRegionEdit {
            operation: LiveListOperation::Insert,
            index: installed.regions.len() as u16,
            destination: 0,
            value: Some(region),
        };
        let gain = Edit::Mutation(
            Mutation::LiveGainEdit(LiveGainEdit { gain: 2.0 }),
            LiveEditDelivery::Preview,
        );
        let mut draft = Draft::default();
        draft.sync(&model);
        draft.queue(gain.clone(), &installed);
        draft.queue(Edit::Apply, &installed);
        let released = draft.authored.clone().unwrap();
        draft.sent(Some(1));
        draft.settle(1, true);
        assert_eq!(
            draft.next(&model).unwrap().delivery,
            LiveEditDelivery::Apply
        );
        draft.sent(Some(2));
        draft.queue(Edit::FirstRegionPreview(insert.clone()), &installed);
        draft.queue(Edit::AbortRegion(8), &installed);
        assert_eq!(draft.authored.as_ref(), Some(&released));
        // Native Settings may publish the Apply before its correlated reply.
        let mut snapshot = model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.livepolicyversion += 1;
        snapshot.settingsstate.workflows.live.policy = released.clone();
        model.reduce_event(ApplicationEvent::SettingsSettingsChanged(SettingsChanged {
            snapshot,
        }));
        draft.sync(&model);
        assert!(draft.pending());
        draft.settle(2, true);
        draft.sync(&model);
        assert!(!draft.pending() && !draft.active());

        // Even a previously accepted Preview equal to installed Settings owns
        // a native draft. Retry preserves its region preview and ordered undo.
        draft.queue(gain, &released);
        draft.sent(Some(3));
        draft.settle(3, true);
        assert!(draft.has_open_preview());
        draft.queue(Edit::FirstRegionPreview(insert.clone()), &released);
        draft.sent(Some(4));
        draft.settle(4, false);
        draft.queue(Edit::AbortRegion(8), &released);
        assert_eq!(draft.authored.as_ref(), Some(&released));
        assert!(draft.next(&model).is_none());
        draft.queue(Edit::Retry, &released);
        assert_eq!(
            draft.next(&model).unwrap().mutation,
            Mutation::LiveRegionEdit(insert.clone())
        );
        draft.sent(Some(5));
        draft.settle(5, true);
        let undo = draft.next(&model).unwrap();
        assert_eq!(undo.delivery, LiveEditDelivery::Preview);
        assert_eq!(
            undo.mutation,
            Mutation::LiveRegionEdit(LiveRegionEdit {
                operation: LiveListOperation::Remove,
                value: None,
                ..insert
            })
        );
        draft.sent(Some(6));
        draft.settle(6, true);
        assert!(draft.has_open_preview());
        draft.queue(Edit::Cancel, &released);
        assert_eq!(
            draft.next(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
    }
}
