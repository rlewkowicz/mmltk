use super::{catalog::Metric, history::History};
use crate::generated::{
    TrainingHistoryPage, TrainingMetricSource, TrainingOpenedRun, TrainingRecord,
    TrainingSelection, TrainingSnapshot, TrainingSourceCatalog,
};

/// Run-scoped observations never move with the visible model or with plot storage.
#[derive(Default)]
struct Conditions {
    /// Run identity to which pending history warnings belong.
    run: String,
    /// Highest count of omitted chart summaries observed for this run.
    omitted: u64,
    /// Latest native count of records dropped before ingestion.
    dropped: u64,
    /// Whether the chart omission notice needs updating.
    chart_dirty: bool,
    /// Whether the dropped record notice needs updating.
    dropped_dirty: bool,
}
impl Conditions {
    /// Reset counts and request notice updates when the run identity changes.
    fn set_run(&mut self, run: &str) {
        if self.run != run {
            self.run.clear();
            self.run.push_str(run);
            self.omitted = 0;
            self.dropped = 0;
            self.chart_dirty = true;
            self.dropped_dirty = true;
        }
    }
    /// Raise the omission high-water mark without double counting replayed summaries.
    fn observe_omitted(&mut self, count: u64) {
        if count > self.omitted {
            self.omitted = count;
            self.chart_dirty = true;
        }
    }
    /// Record changes to the native drop total, including resets.
    fn observe_dropped(&mut self, count: u64) {
        if self.dropped != count {
            self.dropped = count;
            self.dropped_dirty = true;
        }
    }
}

/// Only a different admitted dataset retires picks at otherwise identical coordinates.
#[derive(Default)]
pub(super) struct Changes {
    /// Bit mask of plots whose visible measurements changed.
    pub(super) charts: u16,
    /// Whether existing point selections refer to a replaced dataset.
    pub(super) source_replaced: bool,
}

impl Changes {
    /// Invalidate every chart and retire point identities for a different dataset.
    pub(super) const REPLACED: Self = Self {
        charts: u16::MAX,
        source_replaced: true,
    };
}

/// One bounded run's source collection. The native catalog supplies order and
/// default policy; selection addresses a retained slot without moving its history.
pub(super) struct RunHistory {
    /// Native list of available metric streams and default selection.
    catalog: TrainingSourceCatalog,
    /// Reusable curve pools retained independently of catalog order.
    histories: Vec<History>,
    /// Index of the chosen history slot, absent without a selection.
    selected: Option<usize>,
    /// Native run identifier shared by retained sources.
    pub(super) id: String,
    /// Attempt defining the current record sequence.
    attempt: String,
    /// Last accepted record number in the attempt.
    pub(super) sequence: Option<u64>,
    /// Number of dropped records reported at the last accepted observation.
    pub(super) dropped: u64,
    /// Continuity number advanced on attempts, drops and sequence gaps.
    segment: u64,
    /// Total discarded chart summaries across the run's source slots.
    omitted: u64,
}
impl RunHistory {
    /// Start with one unbound history for clearing plot geometry and admitting the first source.
    fn new(metrics: &[Metric]) -> Self {
        Self {
            catalog: TrainingSourceCatalog {
                available: Vec::new(),
                defaultsource: None,
            },
            // The unbound slot supplies empty curves to retire existing geometry,
            // then becomes the first admitted source without another allocation.
            histories: vec![History::new(metrics)],
            selected: None,
            id: String::new(),
            attempt: String::new(),
            sequence: None,
            dropped: 0,
            segment: 0,
            omitted: 0,
        }
    }
    /// Borrow the selected curves or the first slot when unselected.
    pub(super) fn history(&self) -> &History {
        &self.histories[self.selected.unwrap_or(0)]
    }
    /// Borrow available metric streams in native catalog order.
    pub(super) fn sources(&self) -> &[TrainingMetricSource] {
        &self.catalog.available
    }
    /// Return the bound stream of the selected slot, if present.
    pub(super) fn selected_source(&self) -> Option<&TrainingMetricSource> {
        self.selected
            .and_then(|index| self.histories[index].source.as_ref())
    }
    /// Retire run and attempt data while preserving history allocations.
    pub(super) fn clear(&mut self, metrics: &[Metric]) {
        for history in &mut self.histories {
            history.clear(metrics);
        }
        self.catalog.available.clear();
        self.catalog.defaultsource = None;
        self.selected = None;
        self.id.clear();
        self.attempt.clear();
        self.sequence = None;
        self.dropped = 0;
        self.segment = 0;
        self.omitted = 0;
    }
    /// Reuse retired slots, preserving matching model scalars and selecting the previous or native
    /// default source when possible.
    pub(super) fn reconcile(
        &mut self,
        catalog: &TrainingSourceCatalog,
        metrics: &[Metric],
    ) -> bool {
        if self.catalog == *catalog {
            return false;
        }
        let selected = self.selected_source().cloned();
        let mut replaced = false;
        for source in &catalog.available {
            if self
                .histories
                .iter()
                .any(|history| history.source.as_ref() == Some(source))
            {
                continue;
            }
            // Reuse a retired source's allocations. A weight-only correction may
            // retain its model's scalar samples; unrelated model data is cleared.
            let reusable = |history: &History| {
                history
                    .source
                    .as_ref()
                    .is_none_or(|prior| !catalog.available.contains(prior))
            };
            let index = self
                .histories
                .iter()
                .position(|history| {
                    reusable(history)
                        && history.source.as_ref().is_some_and(|prior| {
                            prior.scope == source.scope && prior.modelid == source.modelid
                        })
                })
                .or_else(|| self.histories.iter().position(reusable))
                .unwrap_or_else(|| {
                    self.histories.push(History::new(metrics));
                    self.histories.len() - 1
                });
            self.histories[index].bind(source, metrics);
            if self.selected == Some(index) {
                replaced = true;
            }
        }
        for history in &mut self.histories {
            if history
                .source
                .as_ref()
                .is_some_and(|source| !catalog.available.contains(source))
            {
                history.clear(metrics);
            }
        }
        self.omitted = self.histories.iter().fold(0_u64, |total, history| {
            total.saturating_add(history.omitted)
        });
        self.catalog.clone_from(catalog);
        let source = selected
            .as_ref()
            .filter(|source| catalog.available.contains(source))
            .or(catalog.defaultsource.as_ref());
        self.selected = source.and_then(|source| {
            self.histories
                .iter()
                .position(|history| history.source.as_ref() == Some(source))
        });
        if selected.as_ref() != self.selected_source() {
            replaced = true;
        }
        replaced
    }
}

/// File cursors, presentation choices and Status acknowledgements stay with
/// their owner when an admitted run takes over a pool of retained measurements.
pub(super) struct SourceHistories {
    /// Bounded measurements and record position for the admitted run.
    pub(super) run: RunHistory,
    /// Generation of the opened saved run, zero before opening.
    pub(super) generation: u64,
    /// Last accepted saved history page cursor, absent before any page.
    pub(super) page: Option<u64>,
    /// Directory whose saved records and selection are being presented.
    directory: String,
    /// Source choice retained across refresh or admission until the run can be matched.
    remembered_source: Option<(String, TrainingMetricSource)>,
    /// Whether a live generation is waiting for its first usable record.
    pending_live: bool,
    /// Latest observed live generation frontier.
    live_generation: u64,
    /// Native selected output summary available alongside recorded sources.
    selection: Option<TrainingSelection>,
    /// Whether to display the selected output in place of charts.
    selected_output: bool,
    /// Warning observations retained by the view even when measurement pools move.
    conditions: Conditions,
}
impl SourceHistories {
    /// Initialize a history pool without admitted records or selected output.
    pub(super) fn new(metrics: &[Metric]) -> Self {
        Self {
            run: RunHistory::new(metrics),
            generation: 0,
            page: None,
            directory: String::new(),
            remembered_source: None,
            pending_live: false,
            live_generation: 0,
            selection: None,
            selected_output: false,
            conditions: Conditions::default(),
        }
    }
    /// Borrow the native training output summary when present.
    pub(super) fn selection(&self) -> Option<&TrainingSelection> {
        self.selection.as_ref()
    }
    /// Report whether the output summary replaces the plots.
    pub(super) fn selected_output(&self) -> bool {
        self.selected_output
    }
    /// Show the summary only when requested and a selection exists.
    pub(super) fn show_selected_output(&mut self, selected: bool) {
        self.selected_output = selected && self.selection.is_some();
    }
    /// Select a bound stream, leaving summary mode and reporting whether the chosen slot changed.
    pub(super) fn select(&mut self, source: &TrainingMetricSource) -> bool {
        let Some(index) = self
            .run
            .histories
            .iter()
            .position(|history| history.source.as_ref() == Some(source))
        else {
            return false;
        };
        let changed = self.run.selected != Some(index);
        self.run.selected = Some(index);
        self.selected_output = false;
        changed
    }
    /// Refresh the output summary and exit summary mode if it disappears.
    fn replace_selection(&mut self, selection: &Option<TrainingSelection>) {
        if &self.selection != selection {
            self.selection.clone_from(selection);
        }
        if self.selection.is_none() {
            self.selected_output = false;
        }
    }
    /// Clear admitted measurements, saved page progress and output selection while retaining
    /// reusable storage.
    pub(super) fn clear(&mut self, metrics: &[Metric]) {
        self.run.clear(metrics);
        self.generation = 0;
        self.page = None;
        self.selection = None;
        self.selected_output = false;
    }
    /// Switch runs, taking a populated cache only for a matching nonempty identity.
    fn replace_run(&mut self, id: &str, cached: Option<&mut RunHistory>, metrics: &[Metric]) {
        self.clear(metrics);
        if let Some(cached) = cached
            && cached.sequence.is_some()
            && !id.is_empty()
            && cached.id == id
        {
            std::mem::swap(&mut self.run, cached);
        } else {
            self.run.id.push_str(id);
        }
        self.conditions.set_run(id);
    }

    /// Reconcile available streams and restore a remembered choice only for a continuing run.
    fn reconcile_catalog(
        &mut self,
        catalog: &TrainingSourceCatalog,
        metrics: &[Metric],
        can_continue: impl FnOnce(&str) -> bool,
    ) -> bool {
        let mut replaced = self.run.reconcile(catalog, metrics);
        if let Some((id, source)) = self.remembered_source.take()
            && id == self.run.id
            && can_continue(&id)
        {
            replaced |= self.select(&source);
        }
        replaced
    }

    /// Reconcile live generations with eligible cached curves, preserving the displayed copy and
    /// admitting current records and evaluations.
    pub(super) fn rebase_live(
        &mut self,
        training: &TrainingSnapshot,
        cached: Option<&mut RunHistory>,
        prefer_saved: bool,
        can_continue: impl Fn(&str) -> bool,
        metrics: &[Metric],
    ) -> Changes {
        let generation = training.local.generationfrontier;
        let new_generation = self.live_generation != generation;
        // Browse and Current run can both hold this session. Preserve the
        // displayed curves and source, even if the other copy is older.
        let saved_copy = new_generation
            && prefer_saved
            && cached.as_ref().is_some_and(|saved| {
                saved.sequence.is_some() && saved.id == self.run.id && can_continue(&saved.id)
            });
        if (training.local.progress.sequence == 0 || training.metrics.is_none())
            && (training.local.active || self.pending_live || new_generation)
        {
            if self.pending_live && !new_generation {
                return Changes::default();
            }
            self.remembered_source = None;
            if !saved_copy && self.run.sequence.is_some() && can_continue(&self.run.id) {
                if let Some(cached) = cached
                    && (cached.sequence.is_none()
                        || cached.id == self.run.id
                        || !can_continue(&cached.id))
                {
                    std::mem::swap(&mut self.run, cached);
                } else if let Some(source) = self.run.selected_source().cloned() {
                    self.remembered_source = Some((self.run.id.clone(), source));
                }
            }
            self.clear(metrics);
            self.pending_live = true;
            self.live_generation = generation;
            return Changes::REPLACED;
        }
        let Some(record) = &training.metrics else {
            if self.run.sequence.is_some()
                || !self.run.catalog.available.is_empty()
                || self.selection.is_some()
            {
                self.clear(metrics);
                return Changes::REPLACED;
            }
            return Changes::default();
        };
        let mut changed = Changes::default();
        if self.run.id != record.runid
            || saved_copy
            || (new_generation && !can_continue(&record.runid))
        {
            self.replace_run(
                &record.runid,
                cached.filter(|_| can_continue(&record.runid)),
                metrics,
            );
            self.conditions.observe_omitted(self.run.omitted);
            self.conditions.observe_dropped(self.run.dropped);
            changed = Changes::REPLACED;
        }
        self.pending_live = false;
        self.live_generation = generation;
        if self.reconcile_catalog(&training.sources.catalog, metrics, can_continue) {
            changed = Changes::REPLACED;
        }
        changed.charts |= self.ingest(record, metrics);
        for observation in &training.sources.observations {
            changed.charts |= self.ingest_observation(observation, metrics);
        }
        self.replace_selection(&training.sources.selected);
        changed
    }
    /// Reconcile directory and opened run, accepting only advancing history cursors for the current
    /// generation.
    pub(super) fn rebase_saved(
        &mut self,
        directory: &str,
        opened: Option<&TrainingOpenedRun>,
        page: Option<&TrainingHistoryPage>,
        metrics: &[Metric],
    ) -> Changes {
        let mut changed = Changes::default();
        if self.directory != directory {
            self.clear(metrics);
            self.remembered_source = None;
            self.directory.clear();
            self.directory.push_str(directory);
            changed = Changes::REPLACED;
        }
        let Some(opened) = opened else {
            if self.generation != 0
                || !self.run.id.is_empty()
                || !self.run.catalog.available.is_empty()
                || self.selection.is_some()
            {
                self.remembered_source = self
                    .run
                    .selected_source()
                    .cloned()
                    .map(|source| (self.run.id.clone(), source));
                self.clear(metrics);
                changed = Changes::REPLACED;
            }
            return changed;
        };
        let run = opened.run.as_ref().map_or("", |run| run.runid.as_str());
        if self.generation != opened.generation || self.run.id != run {
            if self.run.id == run
                && let Some(source) = self.run.selected_source()
            {
                self.remembered_source = Some((self.run.id.clone(), source.clone()));
            }
            self.replace_run(run, None, metrics);
            self.generation = opened.generation;
            changed = Changes::REPLACED;
        }
        let Some(run) = &opened.run else {
            self.remembered_source = None;
            return changed;
        };
        if self.reconcile_catalog(&run.sources, metrics, |_| true) {
            changed = Changes::REPLACED;
        }
        self.replace_selection(&opened.selected);
        if let Some(page) = page
            && page.generation == self.generation
            && self.page.is_none_or(|cursor| page.nextcursor > cursor)
        {
            for record in &page.records {
                changed.charts |= self.ingest(record, metrics);
            }
            self.page = Some(page.nextcursor);
        }
        changed
    }
    /// Accept newer records for this run, splitting continuity across attempts, drops and sequence
    /// gaps.
    pub(super) fn ingest(&mut self, record: &TrainingRecord, metrics: &[Metric]) -> u16 {
        let run = &mut self.run;
        if run.id != record.runid {
            return 0;
        }
        let attempt_changed = run.attempt != record.attemptid;
        if attempt_changed {
            run.sequence = None;
            run.dropped = 0;
            for history in &mut run.histories {
                history.begin_attempt();
            }
        }
        if run
            .sequence
            .is_some_and(|sequence| record.sequence <= sequence)
        {
            return 0;
        }
        if attempt_changed
            || record.droppedbefore > run.dropped
            || run
                .sequence
                .is_some_and(|sequence| sequence.checked_add(1) != Some(record.sequence))
        {
            run.segment = run.segment.wrapping_add(1);
        }
        run.attempt.clone_from(&record.attemptid);
        run.sequence = Some(record.sequence);
        run.dropped = record.droppedbefore;
        self.conditions.set_run(&record.runid);
        self.conditions.observe_dropped(record.droppedbefore);
        self.ingest_history(record, metrics, false)
    }
    /// Replay an evaluation only for the current run and attempt without advancing the live record
    /// cursor.
    pub(super) fn ingest_observation(
        &mut self,
        record: &TrainingRecord,
        metrics: &[Metric],
    ) -> u16 {
        if self.run.id != record.runid || self.run.attempt != record.attemptid {
            return 0;
        }
        self.ingest_history(record, metrics, true)
    }
    /// Feed matching histories, count new omissions and return changed chart bits for the selected
    /// source.
    fn ingest_history(&mut self, record: &TrainingRecord, metrics: &[Metric], replay: bool) -> u16 {
        let run = &mut self.run;
        let source = record.metric_source();
        let mut changed = 0;
        for (index, history) in run.histories.iter_mut().enumerate() {
            let omitted = history.omitted;
            let Some(source_changed) =
                history.ingest(record, &source, replay, run.segment, metrics)
            else {
                continue;
            };
            run.omitted = run.omitted.saturating_add(history.omitted - omitted);
            self.conditions.observe_omitted(run.omitted);
            if run.selected == Some(index) {
                changed |= source_changed;
            }
            if replay {
                break;
            }
        }
        changed
    }
    /// Update changed run warnings under distinct origins for live and saved histories.
    pub(super) fn publish_conditions(
        &mut self,
        notices: &mut crate::view_model::notices::NoticeStore,
        saved: bool,
    ) {
        use crate::view_model::notices::{Origin, warning};
        let conditions = &mut self.conditions;
        if std::mem::take(&mut conditions.chart_dirty) {
            let omitted = conditions.omitted;
            notices.run_condition(if saved { Origin::ChartSaved } else { Origin::Chart }, &conditions.run, omitted > 0,
                || warning("Chart history incomplete", format!("Charts omit {omitted} older disconnected summaries; saved history remains unchanged.")));
        }
        if std::mem::take(&mut conditions.dropped_dirty) {
            let dropped = conditions.dropped;
            notices.run_condition(
                if saved {
                    Origin::HistoryDroppedSaved
                } else {
                    Origin::HistoryDropped
                },
                &conditions.run,
                dropped > 0,
                || {
                    warning(
                        "History incomplete",
                        format!("{dropped} training records were dropped."),
                    )
                },
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{TRAINING_MODEL_CAPACITY, TrainingRecordScope};

    #[test]
    fn source_replacement_reuses_the_bounded_pool_and_curve_capacity() {
        let metrics = super::super::catalog::catalog();
        let mut histories = RunHistory::new(&metrics);
        let mut catalog = super::super::tests::all_sources();
        histories.reconcile(&catalog, &metrics);
        let capacity: Vec<_> = histories
            .histories
            .iter()
            .map(|history| {
                history
                    .curves
                    .iter()
                    .map(|curve| curve.buckets.capacity())
                    .collect::<Vec<_>>()
            })
            .collect();
        for replacement in 1..4 {
            for source in &mut catalog.available {
                if source.scope == TrainingRecordScope::Model {
                    source.modelid += 100;
                }
            }
            catalog.defaultsource = Some(catalog.available[replacement].clone());
            histories.clear(&metrics);
            histories.reconcile(&catalog, &metrics);
            assert_eq!(histories.histories.len(), TRAINING_MODEL_CAPACITY + 1);
            assert_eq!(histories.selected_source(), catalog.defaultsource.as_ref());
            for (history, capacities) in histories.histories.iter().zip(&capacity) {
                for (curve, capacity) in history.curves.iter().zip(capacities) {
                    assert_eq!(curve.buckets.capacity(), *capacity);
                    assert!(curve.buckets.is_empty());
                }
            }
        }
    }
}
