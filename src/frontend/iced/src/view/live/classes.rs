use super::Message;
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{
    image_assist::{bounds, choice, scalar},
    status_text,
};
use crate::view_model::{ApplicationModel, LiveDraw};
use iced::widget::{column, container, keyed_column, row, text};
use std::collections::VecDeque;

pub(super) use crate::generated::LiveClassEditOrLiveRegionEditOrLiveLayerEditOrLiveSeedEditOrLiveGainEditOrLivePolicyResetVariant as Mutation;

#[derive(Debug, Clone)]
pub enum Edit {
    Class(LiveClassKey, Option<f32>, LiveEditDelivery),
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
    hold: u64,
    binding: LiveSpatialBinding,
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
            a.operation == LiveListOperation::Replace
                && a.operation == b.operation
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
    pub(super) fn queue(&mut self, edit: Edit, installed: &LiveDetectionPolicy) {
        self.queue_with_slider(edit, installed, None);
    }
    pub(super) fn end_assist_slider(&mut self) {
        self.last_assist_slider = None;
    }
    pub(super) fn queue_with_slider(
        &mut self,
        edit: Edit,
        installed: &LiveDetectionPolicy,
        assist_slider: Option<super::assist::Slider>,
    ) {
        let prior_slider = self.last_assist_slider.take();
        if let Edit::AbortRegion(id) = edit {
            self.abort_region(id, installed);
            return;
        }
        let edit = if let Edit::ReleaseClass(key) = edit {
            if self.dragging_class.take().as_ref() != Some(&key) {
                return;
            }
            Edit::Apply
        } else {
            edit
        };
        if matches!(edit, Edit::Apply) && self.authored.is_none() {
            return;
        }
        if matches!(edit, Edit::Retry) {
            if !self.disconnected {
                self.refused = false;
            }
            return;
        }
        if matches!(edit, Edit::Cancel) {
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
            return;
        }
        let mut begins_region = matches!(edit, Edit::FirstRegionPreview(_));
        if begins_region {
            self.region_inherits_preview = self.has_open_preview();
        }
        let draft = self.authored.get_or_insert_with(|| installed.clone());
        let edit = match edit {
            Edit::FirstRegionPreview(edit) => {
                Edit::Mutation(Mutation::LiveRegionEdit(edit), LiveEditDelivery::Preview)
            }
            Edit::Class(key, threshold, delivery) => {
                self.dragging_class = (delivery == LiveEditDelivery::Preview).then(|| key.clone());
                let index = draft.classes.iter().position(|row| row.key == key);
                let (operation, value) = if let Some(threshold) = threshold {
                    let mut row = default_liveclassoverride().expect("native class override");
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
                        return;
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
        let (mutation, delivery) = match edit {
            Edit::Mutation(m, d) => {
                if !reflect_edit(draft, &m) {
                    return;
                }
                (m, d)
            }
            Edit::Apply => (
                Mutation::LivePolicyReset(LivePolicyReset {}),
                LiveEditDelivery::Apply,
            ),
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
            Edit::Retry
            | Edit::Class(..)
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
            begins_region |= self.queue.pop_back().unwrap().begins_region;
        }
        self.queue.push_back(Queued {
            mutation,
            delivery,
            begins_region,
            committed: matches!(delivery, LiveEditDelivery::Commit | LiveEditDelivery::Apply)
                .then(|| draft.clone()),
        });
        self.last_assist_slider = assist_slider;
    }
    pub(super) fn next(&self, model: &ApplicationModel) -> Option<LivePolicyEdit> {
        if self.click.is_some()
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
    }
    pub(super) fn settle(&mut self, id: u64, ok: bool) {
        if self.sent != Some(id) {
            return;
        }
        self.sent = None;
        if !ok {
            self.refused = true;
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
    pub(super) fn admit_click(
        &mut self,
        correlation: u64,
        request: LiveAssistClick,
        hold: u64,
        binding: LiveSpatialBinding,
    ) {
        debug_assert!(self.click.is_none());
        self.click = Some(AdmittedClick {
            correlation,
            request,
            hold,
            binding,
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

    /// A confirmed Seed was already applied natively. Its matching receipt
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
        if live.heldselection != click.hold || live.hold != LiveHoldPhase::Held {
            self.click = None;
            return None;
        }
        let admission = click.admission?;
        let result = live.assistresult.as_ref().filter(|r| {
            r.request == click.request && live.revision > admission && !live.assistpending
        })?;
        let AdmittedClick {
            request, binding, ..
        } = self.click.take().unwrap();
        if !result.eligible || self.disconnected {
            return None;
        }
        let operation = request.seed?;
        let draft = self.authored.get_or_insert_with(|| installed.clone());
        let Some(layer) = draft.layers.iter_mut().find(|l| l.id == request.layer) else {
            return None;
        };
        layer.binding = Some(binding);
        layer.recipe.seeds.push(AssistSeed {
            operation,
            x: request.x,
            y: request.y,
        });
        Some(layer.id.value)
    }
    pub(super) fn recovery(&self) -> Element<'static, Message> {
        if self.disconnected || self.refused {
            column![status_text(if self.disconnected {"The connection changed. The draft is retained for inspection. Cancel to return to the installed policy."}else{"Policy delivery failed. Retry this edit or cancel the draft."}),row![choice("live.policy.retry".into(),"Retry",false,(!self.disconnected).then_some(Message::Policy(Edit::Retry))),choice("live.policy.cancel".into(),"Cancel draft",false,Some(Message::Policy(Edit::Cancel)))].spacing(4)].into()
        } else {
            column![].into()
        }
    }
}

pub(crate) fn decision(d: &LiveDecision) -> String {
    format!(
        "Raw confidence {:.3} · Evidence {} · Adjusted score {:.3} · threshold {:.3}",
        d.raw,
        if d.evidenceavailable {
            format!("{:+.3}", d.evidence)
        } else {
            "unavailable (raw fallback)".into()
        },
        d.adjusted,
        d.threshold
    )
}

fn catalog_image<'a>(
    state: &LiveSnapshot,
    draw: &'a LiveDraw<'_>,
    revision: u64,
) -> Option<&'a LiveImageMetadata> {
    let (image, catalog) = if state.hold == LiveHoldPhase::Held {
        (draw.held()?, state.heldcatalog.as_ref()?)
    } else {
        let image = draw.native()?;
        if state.admittedmodel.as_ref()?.generation != image.modelgeneration {
            return None;
        }
        (image, &state.catalog)
    };
    (image.analyzed && revision != 0 && catalog.revision == revision).then_some(image)
}

pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    policy: &'a LiveDetectionPolicy,
    global: f32,
    editable: bool,
    draw: Option<&LiveDraw<'_>>,
) -> Element<'a, Message> {
    let mut by_class = vec![Vec::new(); model.live_catalog_rows.len()];
    let paired = draw.and_then(|draw| {
        catalog_image(
            model.live_snapshot.as_ref()?,
            draw,
            model.live_catalog_rows.first()?.cursor.revision,
        )
    });
    if let Some(image) = paired {
        for decision in &image.decisions {
            if let Some(group) = usize::try_from(decision.classreference)
                .ok()
                .and_then(|i| by_class.get_mut(i))
            {
                group.push(decision);
            }
        }
    }
    let rows = model
        .live_catalog_rows
        .iter()
        .zip(by_class)
        .map(|(page, decisions)| {
            let reference = page.cursor.row;
            let prefix = format!("live.class.{}.{}", page.cursor.revision, reference);
            let mut field = column![].spacing(4);
            if let Some(key) = &page.key {
                let entry = policy
                    .classes
                    .iter()
                    .enumerate()
                    .find(|(_, c)| c.key == *key);
                let threshold = entry.map_or(global, |(_, c)| c.threshold);
                let change = move |value, delivery| {
                    Message::Policy(Edit::Class(key.clone(), Some(value), delivery))
                };
                field = field.push(text(key.name.value.as_str())).push(status_text(
                    if entry.is_some() {
                        "Class override"
                    } else {
                        "Inherits global confidence"
                    },
                ));
                if editable {
                    field = field.push(scalar(
                        format!("{prefix}.threshold"),
                        "Confidence",
                        threshold,
                        bounds(constraint_liveclassoverridethreshold()),
                        0.01,
                        move |v| change(v, LiveEditDelivery::Preview),
                        Message::Policy(Edit::ReleaseClass(key.clone())),
                    ));
                } else {
                    field = field.push(text(format!("Confidence {threshold:.2}")));
                }
                if entry.is_some() {
                    field = field.push(choice(
                        format!("{prefix}.reset"),
                        "Inherit global",
                        false,
                        editable.then(|| {
                            Message::Policy(Edit::Class(
                                key.clone(),
                                None,
                                LiveEditDelivery::Commit,
                            ))
                        }),
                    ));
                } else {
                    field = field.push(choice(
                        format!("{prefix}.override"),
                        format!("Override {global:.2}"),
                        false,
                        (editable
                            && policy.classes.len()
                                < constraint_livedetectionpolicyclasses().maximum_items as usize)
                            .then(|| change(global, LiveEditDelivery::Commit)),
                    ));
                }
            } else {
                field = field.push(text(format!("Raw output slot {reference}")));
            }
            if !decisions.iter().any(|d| d.display) {
                field = field.push(
                    container(status_text(if decisions.is_empty() {
                        "No paired detections"
                    } else {
                        "No displayed detections"
                    }))
                    .id(format!("{prefix}.empty")),
                );
            }
            for d in decisions {
                field = field.push(
                    container(status_text(format!(
                        "Proposal {}/{} · {}",
                        d.region,
                        d.candidate,
                        decision(d)
                    )))
                    .id(format!("{prefix}.proposal.{}.{}", d.region, d.candidate)),
                );
            }
            (
                (page.cursor.revision, reference),
                container(field).id(prefix).into(),
            )
        });
    if model.live_catalog_rows.is_empty() {
        status_text("Enable a model to load its class catalog").into()
    } else {
        keyed_column(rows).spacing(8).into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn retained_frames_keep_their_own_catalog_meaning() {
        use crate::presentation_surface as surface;
        use crate::view_model::test_support::{
            bootstrapped, draw_live_image, live_image, screen_editing,
        };
        surface::reset_test_releases();
        let mut model = bootstrapped();
        let mut state = screen_editing();
        state.capture.mode = LiveCaptureMode::Processing;
        let settings = &model.settings_snapshot.as_ref().unwrap().settingsstate;
        state.admittedmodel = Some(LiveReadyModel {
            model: LiveModelSelection {
                selection: project_model_settings(settings, FeatureId::Live).unwrap(),
                engine: settings.workflows.live.engine,
            },
            task: ModelTask::Keypoints,
            generation: 5,
            hasmasks: false,
            haskeypoints: true,
        });
        state.catalog.revision = 12;
        let mut image = live_image(&state, 4, false);
        image.analyzed = true;
        image.modelgeneration = 5;
        state.frame = image.frame.clone();
        model.live_snapshot = Some(state);
        let read = draw_live_image(&mut model, &image, 1);
        let paired = |model: &ApplicationModel, revision| {
            let draw = model.live_draw().unwrap();
            catalog_image(model.live_snapshot.as_ref().unwrap(), &draw, revision) == Some(&image)
        };
        assert!(paired(&model, 12));
        assert!(!paired(&model, 11));
        model
            .live_snapshot
            .as_mut()
            .unwrap()
            .admittedmodel
            .as_mut()
            .unwrap()
            .generation += 1;
        assert!(!paired(&model, 12));

        let state = model.live_snapshot.as_mut().unwrap();
        state.hold = LiveHoldPhase::Held;
        state.heldselection = 9;
        state.heldframe = Some(image.frame.clone());
        let mut held = state.catalog.clone();
        held.revision = 11;
        state.heldcatalog = Some(held);
        assert!(paired(&model, 11));
        assert!(!paired(&model, 12));
        model.live_snapshot.as_mut().unwrap().heldselection = 0;
        assert!(!paired(&model, 11));
        drop(read);
        assert!(model.live_draw().is_none());
        surface::reset_test_releases();
    }

    #[test]
    fn class_gesture_keeps_the_latest_value_and_waits_for_commit_settings() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut draft = Draft::default();
        let mut row = default_liveclassoverride().unwrap();
        row.key.catalog = 22;
        row.key.name.value = "tool".to_owned();
        let installed = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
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
            (11, LiveEditDelivery::Preview),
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
            Mutation::LiveGainEdit(LiveGainEdit { gain: 2.0 }),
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
                    let mut model = crate::view_model::test_support::bootstrapped();
                    let installed = model
                        .settings_snapshot
                        .as_ref()
                        .unwrap()
                        .settingsstate
                        .workflows
                        .live
                        .policy
                        .clone();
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
        let mut model = crate::view_model::test_support::bootstrapped();
        let installed = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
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
