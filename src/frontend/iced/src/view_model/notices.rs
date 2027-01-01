//! Session-only observations. Rows and source acknowledgements have separate lifetimes.
use super::{ApplicationIntentEndpoint, UiError, UiErrorKind};
use crate::generated::FeatureId;
use std::collections::VecDeque;
use std::sync::Arc;

/// Bounds retained ordinary notices before the oldest is evicted.
pub const CAPACITY: usize = 128;
/// Limits combined local title and detail length to 64 KiB.
const LOCAL_TEXT_LIMIT: usize = 64 * 1024;
/// Bounds the number of independent source histories tracked by the store.
const SOURCE_CAPACITY: usize = 192;

/// Identifies a retained notification independently of position.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct NoticeId(
    /// Stores the monotonically allocated row number.
    pub u64,
);
/// Determines the visual urgency of a notice.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Severity {
    /// Marks an advisory or busy condition.
    Warning,
    /// Marks a failure requiring attention.
    Error,
}
/// Tracks clipboard feedback for the current notice content.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum CopyState {
    /// Indicates that no copy result is being displayed.
    #[default]
    Idle,
    /// Waits for the outstanding clipboard operation.
    Pending,
    /// Confirms that the current content reached the clipboard.
    Copied,
    /// Reports that copying the requested content failed.
    Failed,
}
/// Separates independent notification sources for acknowledgement and deduplication.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Origin {
    /// Tracks terminal execution notices per workflow.
    Compute(
        /// Identifies the feature whose computation produced the notice.
        FeatureId,
    ),
    /// Separates inference capacity warnings by consumer.
    InferenceCapacity(
        /// Names the workflow using the constrained inference resources.
        FeatureId,
    ),
    /// Reports capacity limitations during validation within training.
    TrainingValidationCapacity,
    /// Groups limitations affecting the current training setup.
    TrainingLimitation,
    /// Identifies training support information that requires attention.
    TrainingSupport,
    /// Tracks a failure attributable to a specific model and training session.
    TrainingModel(
        /// Indexes a reusable source slot reserved for training model failures.
        usize,
    ),
    /// Tracks dataset compilation outcomes.
    Dataset,
    /// Groups model preparation outcomes by requesting feature.
    Model(
        /// Identifies the workflow whose model selection was rejected.
        FeatureId,
    ),
    /// Reports remote provider offer operations.
    Provider,
    /// Reports remote training session and reconciliation problems.
    Remote,
    /// Tracks checkpoint inspection failures independently of training execution.
    Checkpoint,
    /// Identifies failures from the file picker lifecycle.
    Dialog,
    /// Separates terminal save failures from other document commands.
    AnnotationSave,
    /// Reports annotation document operations outside the save outcome.
    Annotation,
    /// Tracks dataset opening and preview failures for Explore.
    Explore,
    /// Reports dataset export failures separately from browsing.
    ExploreExport,
    /// Covers rendering and control presentation problems.
    Presentation,
    /// Tracks failures of requested viewer upscaling.
    Upscale,
    /// Reports prediction source inspection problems.
    PredictionInspection,
    /// Identifies unavailable prediction previews.
    PredictionPreview,
    /// Identifies feedback about the Live preview surface.
    LivePreview,
    /// Reports Live desktop capture or transfer problems.
    LiveDesktop,
    /// Identifies issues with Live assistance.
    LiveAssist,
    /// Tracks warnings about Live frame delivery cadence.
    LivePacing,
    /// Records a specific accepted request's failed outcome.
    Request(
        /// Identifies the endpoint that received the request.
        ApplicationIntentEndpoint,
        /// Distinguishes occurrences by issued correlation regardless of delivery order.
        u64,
    ),
    /// Indicates rejection of a workspace interaction.
    Interaction(
        /// Carries the interaction endpoint ID supplied by the rejection.
        u64,
    ),
    /// Reports issues loading training run history.
    History,
    /// Tracks omissions in the current run's metrics history.
    HistoryDropped,
    /// Tracks missing history separately for a saved run.
    HistoryDroppedSaved,
    /// Groups issues displaying current training charts.
    Chart,
    /// Groups issues displaying charts from saved training output.
    ChartSaved,
    /// Identifies unavailable GPU selections per feature.
    Gpu(
        /// Specifies the workflow whose configured device is missing.
        FeatureId,
    ),
    /// Reports settings issues such as unusable preference ranges.
    Settings,
    /// Tracks failures of the underlying application connection.
    Transport,
    /// Reports violations of expected message or state invariants.
    Protocol,
    /// Groups clipboard write failures without recursively copying errors.
    Clipboard,
    /// Records local admission errors before a request is accepted.
    Admission(
        /// Keys the admission episode to the attempted action.
        ApplicationIntentEndpoint,
    ),
    /// Separates editor diagnostics by workflow.
    Editor(
        /// Names the feature containing the affected editor.
        FeatureId,
    ),
    /// Tracks failures reconciling the prediction output total.
    PredictionTotal,
    /// Represents the separate warning for evicted notices.
    Overflow,
}
/// Retains a diagnostic with its source, content revision and clipboard state.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Notice {
    /// Keeps interaction with this row stable across changes of position.
    pub id: NoticeId,
    /// Associates the notice with its acknowledgement history.
    pub origin: Origin,
    /// Classifies the diagnostic for warning or error presentation.
    pub severity: Severity,
    /// Owns the heading and explanatory text shown to the user.
    pub error: UiError,
    /// Distinguishes content changes from attempts to copy the same message.
    pub content_version: u64,
    /// Counts reported occurrences, including losses summarized by overflow.
    pub occurrences: u64,
    /// Exposes clipboard feedback for the current row.
    pub copy_state: CopyState,
    /// Sequences copy attempts independently of content revisions.
    copy_attempt: u64,
    /// Identifies the one outstanding clipboard completion this row can accept.
    pending_copy: Option<Identity>,
    /// Distinguishes the retained content across independently mutated store clones.
    presentation: Presentation,
}
impl Notice {
    /// Join the heading and detail with a blank line for clipboard output.
    pub fn copy_text(&self) -> String {
        format!("{}\n\n{}", self.title, self.detail)
    }
    /// Borrow the identity associated with this version of the displayed row.
    pub fn presentation(&self) -> &Presentation {
        &self.presentation
    }
    /// Emit the message and row identity when browser surface tracing is enabled.
    fn trace(&self, _event: &str) {
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled() {
            let message = self.copy_text();
            if let Ok(message) = js_sys::JSON::stringify(&wasm_bindgen::JsValue::from_str(&message))
                && let Some(message) = message.as_string()
            {
                crate::presentation_surface::emit_surface_trace(&format!(
                    "{{\"event\":\"iced.notice.{_event}\",\"notice_id\":{},\"origin\":\"{:?}\",\"content_version\":{},\"message\":{message}}}",
                    self.id.0, self.origin, self.content_version,
                ));
            }
        }
    }
}
impl std::ops::Deref for Notice {
    /// Exposes the underlying UI diagnostic to notice consumers.
    type Target = UiError;
    /// Borrow the diagnostic without duplicating its title or detail.
    fn deref(&self) -> &Self::Target {
        &self.error
    }
}
/// Binds an asynchronous clipboard result to the exact attempt and row content.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CopyToken {
    /// Selects the notice that initiated the clipboard operation.
    pub id: NoticeId,
    /// Records which text revision was submitted for copying.
    pub content_version: u64,
    /// Captures the per-row attempt number at submission.
    pub attempt: u64,
    /// Prevents coincident attempt counters in independent stores from matching.
    identity: Identity,
    /// Requires the retained content identity to survive until completion.
    presentation: Presentation,
}
/// Tracks the latest acknowledged episode for one bounded notice source.
#[derive(Debug, Clone)]
struct Frontier {
    /// Selects the condition or operation family tracked by this slot.
    origin: Origin,
    /// Orders episodes within the current owner.
    generation: u64,
    /// Remembers delivery or acknowledgement even after a row is dismissed.
    observed: bool,
    /// Locates the retained row for in-place changes when still present.
    row: Option<NoticeId>,
    /// Resets episode tracking when the underlying object changes.
    owner: u64,
    /// Retains a training run name for conditions scoped to a session.
    run: Option<String>,
    /// Distinguishes operations within a training failure source.
    operation: u64,
}
impl Frontier {
    /// Initialize an unobserved source without retaining a displayed row.
    fn new(origin: Origin, owner: u64, generation: u64) -> Self {
        Self {
            origin,
            owner,
            generation,
            observed: false,
            row: None,
            run: None,
            operation: 0,
        }
    }
    /// Rebind the owner and generation and unlink the prior row.
    fn reset(&mut self, owner: u64, generation: u64, observed: bool) {
        self.owner = owner;
        self.generation = generation;
        self.observed = observed;
        self.row = None;
    }
    /// Reject older episodes unless rebasing during bootstrap or switching owners.
    fn advance(&mut self, owner: u64, generation: u64, bootstrap: bool) -> Option<bool> {
        let rebase = self.owner != owner || (bootstrap && generation < self.generation);
        if rebase || generation > self.generation {
            self.reset(owner, generation, false);
        } else if generation < self.generation {
            return None;
        }
        Some(rebase)
    }
    /// Advance an observed condition to its next generation when representable.
    fn clear(&mut self) {
        if self.observed
            && let Some(next) = self.generation.checked_add(1)
        {
            self.reset(self.owner, next, false);
        }
    }
}
/// A clone inherits the same identity. Independent changes in either store
/// remain distinct even when their local revision or attempt counters agree.
#[derive(Debug, Clone, Default)]
struct Identity(
    /// Shares a unique allocation across clones of the same identity.
    Arc<()>,
);
impl PartialEq for Identity {
    /// Compare allocation identity independently of numeric counters.
    fn eq(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.0, &other.0)
    }
}
impl Eq for Identity {}

/// Retained content changes independently of clipboard attempts and source frontiers.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Presentation(
    /// Holds the identity associated with one retained content version.
    Identity,
);
/// Bounds notification history while preserving source acknowledgement and clipboard ownership.
#[derive(Debug, Clone)]
pub struct NoticeStore {
    /// Changes identity when the retained collection's content changes.
    presentation: Presentation,
    /// Keeps ordinary notices in insertion order.
    rows: VecDeque<Notice>,
    /// Stores an eviction summary outside the normal row budget.
    overflow: Option<Notice>,
    /// Accumulates the number of notices displaced by capacity pressure.
    evicted: u64,
    /// Supplies the next row identity subject to checked increment.
    next_id: u64,
    /// Bounds per-source tracking independently of retained messages.
    frontiers: Vec<Frontier>,
    /// Suppresses replay of baseline conditions during snapshot installation.
    bootstrapping: bool,
    /// Distinguishes initial bootstrap from subsequent reconnection.
    initialized: bool,
}
impl Default for NoticeStore {
    /// Start with empty notification and source histories before the first bootstrap.
    fn default() -> Self {
        Self {
            presentation: Presentation::default(),
            rows: VecDeque::with_capacity(CAPACITY),
            overflow: None,
            evicted: 0,
            next_id: 1,
            frontiers: {
                let mut slots = Vec::with_capacity(SOURCE_CAPACITY);
                slots.push(Frontier::new(Origin::Protocol, 0, 0));
                slots
            },
            bootstrapping: false,
            initialized: false,
        }
    }
}
impl NoticeStore {
    /// Borrow the identity of the currently retained notification content.
    pub fn presentation(&self) -> &Presentation {
        &self.presentation
    }
    /// Iterate ordinary notices in order followed by the optional overflow summary.
    pub fn rows(&self) -> impl DoubleEndedIterator<Item = &Notice> {
        self.rows.iter().chain(self.overflow.iter())
    }
    /// Count retained messages including any overflow row.
    pub fn len(&self) -> usize {
        self.rows.len() + usize::from(self.overflow.is_some())
    }
    /// Check that neither ordinary messages nor an overflow summary remain.
    pub fn is_empty(&self) -> bool {
        self.rows.is_empty() && self.overflow.is_none()
    }
    /// Prefer the newest ordinary notice and fall back to the overflow summary.
    pub fn latest(&self) -> Option<&Notice> {
        self.rows.back().or(self.overflow.as_ref())
    }
    /// Look up a retained ordinary or overflow row by identity.
    pub fn get(&self, id: NoticeId) -> Option<&Notice> {
        self.rows().find(|row| row.id == id)
    }
    /// Borrow a matching row exclusively, including the separate summary.
    fn get_mut(&mut self, id: NoticeId) -> Option<&mut Notice> {
        self.rows
            .iter_mut()
            .chain(self.overflow.iter_mut())
            .find(|row| row.id == id)
    }
    /// Advance the notice identity sequence without wrapping on exhaustion.
    fn allocate(&mut self) -> Option<NoticeId> {
        let next = self.next_id.checked_add(1)?;
        let id = NoticeId(self.next_id);
        self.next_id = next;
        Some(id)
    }
    /// Enter baseline installation before projecting bootstrap facts.
    pub(super) fn begin_bootstrap(&mut self) {
        self.bootstrapping = true;
    }
    /// Mark initial state installed and resume regular condition delivery.
    pub(super) fn end_bootstrap(&mut self) {
        self.bootstrapping = false;
        self.initialized = true;
    }
    /// The keyed subtree signals once on entry to the blocked state. Its
    /// recovery is local to the widget and independent of native frame revisions.
    pub(crate) fn blocked_list(&mut self, component: &'static str, site: u32) {
        self.push(Origin::Presentation, UiError::invalid(format!(
            "{component} list {site} contains duplicate items. Its controls are unavailable until the list is valid."
        )));
    }

    /// Accepted request occurrences are already deduplicated by the pending reply owner.
    /// Their delivery order is independent of their issued correlation order.
    pub(super) fn occurrence(
        &mut self,
        endpoint: ApplicationIntentEndpoint,
        correlation: u64,
        error: UiError,
    ) {
        self.push(Origin::Request(endpoint, correlation), error);
    }
    /// Check whether bootstrap suppression currently applies.
    pub(super) fn bootstrapping(&self) -> bool {
        self.bootstrapping
    }
    /// Reserve a source frontier or report exhausted notification capacity.
    fn add_slot(&mut self, origin: Origin, owner: u64, generation: u64) -> Option<usize> {
        if self.frontiers.len() == SOURCE_CAPACITY {
            self.local(
                Origin::Protocol,
                UiError::protocol("Notification source capacity exhausted"),
            );
            return None;
        }
        let index = self.frontiers.len();
        self.frontiers
            .push(Frontier::new(origin, owner, generation));
        Some(index)
    }
    /// Find the frontier for an origin or allocate its first episode.
    fn slot(&mut self, origin: Origin, owner: u64, generation: u64) -> Option<usize> {
        self.frontiers
            .iter()
            .position(|slot| slot.origin == origin)
            .or_else(|| self.add_slot(origin, owner, generation))
    }
    /// Suppress first-bootstrap and rebased episodes, updating previously observed ones only while
    /// their row remains.
    fn deliver(&mut self, index: usize, rebase: bool, payload: impl FnOnce() -> Option<UiError>) {
        let slot = &mut self.frontiers[index];
        if self.bootstrapping && (!self.initialized || rebase) {
            slot.observed = true;
            return;
        }
        if slot.observed {
            let Some(id) = slot.row else { return };
            self.update(id, payload);
            return;
        }
        if self.next_id.checked_add(1).is_none() {
            return;
        }
        let Some(error) = payload() else { return };
        let origin = slot.origin;
        slot.observed = true;
        self.frontiers[index].row = self.push(origin, error);
    }
    /// A source has a fixed slot; operation identities never accumulate in an acknowledgement set.
    pub fn terminal(
        &mut self,
        origin: Origin,
        owner: u64,
        generation: u64,
        error: impl FnOnce() -> Option<UiError>,
    ) {
        let Some(index) = self.slot(origin, owner, generation) else {
            return;
        };
        if let Some(rebase) = self.frontiers[index].advance(owner, generation, self.bootstrapping) {
            self.deliver(index, rebase, error);
        }
    }
    /// Active bootstrap work has no historical terminal to acknowledge.
    pub fn ongoing(&mut self, origin: Origin, owner: u64, generation: u64) {
        if let Some(index) = self.slot(origin, owner, generation) {
            let _ = self.frontiers[index].advance(owner, generation, self.bootstrapping);
        }
    }
    /// A first visual snapshot cannot acknowledge event-only detail it does not carry.
    pub fn visual_condition(
        &mut self,
        origin: Origin,
        owner: u64,
        frame: u64,
        error: Option<UiError>,
    ) {
        let Some(index) = self.slot(origin, owner, frame) else {
            return;
        };
        let slot = &mut self.frontiers[index];
        let Some(rebase) = slot.advance(owner, frame, self.bootstrapping) else {
            return;
        };
        if self.bootstrapping && error.is_none() && (!self.initialized || rebase) {
            slot.observed = false;
            return;
        }
        self.deliver(index, rebase, || error);
    }
    /// Clearing is evidence from the owning action/component, never unrelated input.
    pub fn clear_condition(&mut self, origin: Origin) {
        if let Some(slot) = self.frontiers.iter_mut().find(|slot| slot.origin == origin) {
            slot.clear();
        }
    }
    /// Prepare payloads only for an active condition with an eligible retained row.
    pub fn condition(&mut self, origin: Origin, active: bool, error: impl FnOnce() -> UiError) {
        self.owned_condition(origin, 0, active, error);
    }
    /// Rebase on owner change and deliver or rearm the condition according to its current state.
    fn settle_condition(
        &mut self,
        index: usize,
        owner: u64,
        active: bool,
        error: impl FnOnce() -> UiError,
    ) {
        let slot = &mut self.frontiers[index];
        let rebase = slot.owner != owner;
        if rebase {
            slot.reset(owner, slot.generation, false);
        }
        if active {
            self.deliver(index, rebase, || Some(error()));
        } else {
            if self.bootstrapping && (!self.initialized || rebase) {
                slot.observed = true;
            }
            slot.clear();
        }
    }
    /// Track a condition scoped to a specific native object across repeated observations.
    pub fn owned_condition(
        &mut self,
        origin: Origin,
        owner: u64,
        active: bool,
        error: impl FnOnce() -> UiError,
    ) {
        if let Some(index) = self.slot(origin, owner, 1) {
            self.settle_condition(index, owner, active, error);
        }
    }
    /// Native run names are authoritative ownership, retained once per bounded source.
    pub fn run_condition(
        &mut self,
        origin: Origin,
        run: &str,
        active: bool,
        error: impl FnOnce() -> UiError,
    ) {
        let Some(index) = self.slot(origin, 0, 1) else {
            return;
        };
        let slot = &mut self.frontiers[index];
        if slot.run.as_deref() != Some(run) {
            let Some(generation) = slot.generation.checked_add(1) else {
                return;
            };
            slot.reset(0, generation, self.bootstrapping);
            slot.run = Some(run.to_owned());
        }
        self.settle_condition(index, 0, active, error);
    }
    /// Attribute the failure to its session and model using a bounded reusable source slot.
    pub fn training_failure(
        &mut self,
        operation: u64,
        fact: &crate::generated::TrainingFailure,
        process_detail: Option<&str>,
    ) {
        // The extra source covers model zero. Resolve the exact source and all
        // candidates for reuse in one traversal of the bounded frontiers.
        let mut sources = [None; crate::generated::TRAINING_MODEL_CAPACITY + 1];
        let mut matching = None;
        for (index, slot) in self.frontiers.iter().enumerate() {
            if let Origin::TrainingModel(number) = slot.origin
                && let Some(source) = sources.get_mut(number)
            {
                *source = Some(index);
                if slot.owner == fact.modelid && slot.run.as_deref() == Some(&fact.sessionid) {
                    matching = Some(index);
                    break;
                }
            }
        }
        let index = if let Some(index) = matching {
            index
        } else {
            let Some(number) = sources.iter().position(|source| {
                source.is_none_or(|index| {
                    self.frontiers[index].run.as_deref() != Some(&fact.sessionid)
                })
            }) else {
                self.local(
                    Origin::Protocol,
                    UiError::protocol("Training failure source capacity exhausted."),
                );
                return;
            };
            let Some(index) = sources[number].or_else(|| {
                self.add_slot(Origin::TrainingModel(number), fact.modelid, fact.firstcause)
            }) else {
                return;
            };
            index
        };
        let slot = &mut self.frontiers[index];
        if matching.is_some() && operation < slot.operation && !self.bootstrapping {
            return;
        }
        // A resumed session can reuse a first cause but owns a new operation.
        // A lower reconnect operation or a replaced session seeds a baseline.
        let rebase = if matching.is_none() || operation != slot.operation {
            let baseline = slot.run.is_some() && (matching.is_none() || operation < slot.operation);
            slot.reset(fact.modelid, fact.firstcause, false);
            if matching.is_none() {
                slot.run = Some(fact.sessionid.clone());
            }
            slot.operation = operation;
            baseline
        } else {
            let Some(rebase) = slot.advance(fact.modelid, fact.firstcause, self.bootstrapping)
            else {
                return;
            };
            rebase
        };
        self.deliver(index, rebase, || {
            let mut detail = format!(
                "Session {} · model {}\n{}",
                fact.sessionid, fact.modelid, fact.detail
            );
            if let Some(process) = process_detail {
                detail.push_str("\n\n");
                detail.push_str(process);
            }
            let mut error = failure(detail);
            error.title = "Training model failed";
            Some(error)
        });
    }
    /// Reject oversized diagnostic text with a protocol notice and retain valid local conditions.
    pub fn local(&mut self, origin: Origin, error: UiError) {
        if error
            .title
            .len()
            .checked_add(error.detail.len())
            .is_none_or(|size| size > LOCAL_TEXT_LIMIT)
        {
            self.condition(Origin::Protocol, true, || {
                UiError::protocol("Local notification exceeds the 64 KiB payload limit.")
            });
        } else {
            self.condition(origin, true, || error);
        }
    }
    /// Append a fresh notice, evicting the oldest ordinary row and accounting for its loss when
    /// full.
    fn push(&mut self, origin: Origin, error: UiError) -> Option<NoticeId> {
        let id = self.allocate()?;
        if self.rows.len() == CAPACITY {
            self.remove_row(0);
            self.evicted = self.evicted.saturating_add(1);
            self.update_overflow();
        }
        self.presentation = Presentation::default();
        let row = Notice {
            id,
            origin,
            severity: severity(&error),
            error,
            content_version: 1,
            occurrences: 1,
            copy_state: CopyState::Idle,
            copy_attempt: 0,
            pending_copy: None,
            presentation: self.presentation.clone(),
        };
        row.trace("added");
        self.rows.push_back(row);
        Some(id)
    }
    /// Replace changed content on a retained row and invalidate obsolete copy state.
    fn update(&mut self, id: NoticeId, payload: impl FnOnce() -> Option<UiError>) {
        if let Some(row) = self.get_mut(id) {
            let Some(version) = row.content_version.checked_add(1) else {
                return;
            };
            let Some(error) = payload() else { return };
            if row.error == error {
                return;
            }
            row.content_version = version;
            row.copy_state = CopyState::Idle;
            row.pending_copy = None;
            row.severity = severity(&error);
            row.error = error;
            row.presentation = Presentation::default();
            row.trace("updated");
            self.presentation = row.presentation.clone();
        }
    }
    /// Create or revise the separate eviction summary and synchronize its occurrence count.
    fn update_overflow(&mut self) {
        let error = UiError {
            kind: UiErrorKind::Busy,
            title: "Older notifications removed",
            detail: format!(
                "{} older notifications were removed from this session's bounded history.",
                self.evicted
            ),
        };
        if let Some(row) = &self.overflow {
            self.update(row.id, || Some(error));
        } else if let Some(id) = self.allocate() {
            self.presentation = Presentation::default();
            self.overflow = Some(Notice {
                id,
                origin: Origin::Overflow,
                severity: Severity::Warning,
                error,
                content_version: 1,
                occurrences: self.evicted,
                copy_state: CopyState::Idle,
                copy_attempt: 0,
                pending_copy: None,
                presentation: self.presentation.clone(),
            });
        }
        if let Some(row) = &mut self.overflow
            && row.occurrences != self.evicted
        {
            row.occurrences = self.evicted;
            self.presentation = Presentation::default();
        }
    }
    /// Remove an ordinary row and unlink its source while preserving acknowledgement.
    fn remove_row(&mut self, index: usize) {
        let Some(row) = self.rows.remove(index) else {
            return;
        };
        if let Some(slot) = self
            .frontiers
            .iter_mut()
            .find(|slot| slot.row == Some(row.id))
        {
            slot.row = None;
        }
        self.presentation = Presentation::default();
    }
    /// Acknowledge a retained notice by identity without replaying the same episode.
    pub fn dismiss(&mut self, id: NoticeId) {
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled()
            && let Some(row) = self.get(id)
        {
            row.trace("dismissed");
        }
        if self.overflow.as_ref().is_some_and(|row| row.id == id) {
            self.overflow = None;
            self.evicted = 0;
            self.presentation = Presentation::default();
        } else if let Some(index) = self.rows.iter().position(|row| row.id == id) {
            self.remove_row(index);
        }
    }
    #[cfg(test)]
    pub fn dismiss_all(&mut self) {
        loop {
            let id = self.rows().next().map(|row| row.id);
            let Some(id) = id else {
                break;
            };
            self.dismiss(id);
        }
    }
    /// Mark a row pending and issue an attempt token tied to its content.
    pub fn begin_copy(&mut self, id: NoticeId) -> Option<CopyToken> {
        let row = self.get_mut(id)?;
        row.copy_attempt = row.copy_attempt.checked_add(1)?;
        let identity = Identity::default();
        row.pending_copy = Some(identity.clone());
        row.copy_state = CopyState::Pending;
        Some(CopyToken {
            id,
            content_version: row.content_version,
            attempt: row.copy_attempt,
            identity,
            presentation: row.presentation.clone(),
        })
    }
    /// Accept only a matching outstanding copy token and report clipboard failure when safe.
    pub fn finish_copy(&mut self, token: CopyToken, success: bool) -> bool {
        let Some(row) = self.get_mut(token.id) else {
            return false;
        };
        if row.presentation != token.presentation
            || row.content_version != token.content_version
            || row.copy_attempt != token.attempt
            || row.pending_copy.as_ref() != Some(&token.identity)
            || row.copy_state != CopyState::Pending
        {
            return false;
        }
        row.pending_copy = None;
        row.copy_state = if success {
            CopyState::Copied
        } else {
            CopyState::Failed
        };
        let origin = row.origin;
        if success {
            self.clear_condition(Origin::Clipboard);
        } else if origin != Origin::Clipboard && self.can_report_copy_failure(token.id, origin) {
            self.local(
                Origin::Clipboard,
                UiError {
                    kind: UiErrorKind::Failed,
                    title: "Cannot copy",
                    detail: "The notification could not be written to the clipboard.".into(),
                },
            );
        }
        true
    }
    /// Check that reporting failure can preserve the copied row and its overflow information.
    fn can_report_copy_failure(&self, id: NoticeId, origin: Origin) -> bool {
        match self
            .frontiers
            .iter()
            .find(|slot| slot.origin == Origin::Clipboard)
        {
            // An active condition updates its own row or stays acknowledged.
            Some(slot) if slot.owner == 0 && slot.observed => return true,
            None if self.frontiers.len() == SOURCE_CAPACITY => return false,
            _ => {}
        }
        // A new failure at capacity would evict the oldest row and revise overflow.
        self.rows.len() < CAPACITY
            || (origin != Origin::Overflow && self.rows.front().is_none_or(|row| row.id != id))
    }
}
/// Classify busy notices as warnings and other diagnostic kinds as errors.
fn severity(error: &UiError) -> Severity {
    if error.kind == UiErrorKind::Busy {
        Severity::Warning
    } else {
        Severity::Error
    }
}
#[cfg(test)]
mod tests;

/// Wrap an operation failure detail with the standard error heading.
pub fn failure(detail: impl Into<String>) -> UiError {
    UiError {
        kind: UiErrorKind::Failed,
        title: "Operation failed",
        detail: detail.into(),
    }
}
/// Create an advisory with a supplied static title and owned explanation.
pub fn warning(title: &'static str, detail: impl Into<String>) -> UiError {
    UiError {
        kind: UiErrorKind::Busy,
        title,
        detail: detail.into(),
    }
}
