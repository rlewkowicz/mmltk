//! Bounded, opt-in observations of the same component used by the Dataset card.
//! Fixtures never enter the application model or masquerade as native work.
use super::{Message, pixel_checks::ProbeOutcome, probe, reporting};
use crate::fluent_theme::{Element, Theme};
use crate::generated::*;
use crate::message::Message as RootMessage;
use crate::view::train::dataset::progress;
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Size, Vector};
use std::cell::{Cell, RefCell};

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationCompileResize)]
    //// Begin or verify a browser resize during a specific native compilation.
    pub(super) fn compile_resize(step: u8, generation: f64, revision: f64, begin: bool) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationCompileRoot)]
    //// Associate root draw geometry and scale with native generation and revision.
    fn compile_root(
        generation: f64,
        revision: f64,
        x: f64,
        y: f64,
        width: f64,
        height: f64,
        scale: f64,
    );
}

/// Cover nine dataset states at two widths in both themes.
pub(super) const FIXTURE_COUNT: u8 = 36;
/// Limit bounded dataset observations to 180 frames per case.
pub(super) const OBSERVATION_BUDGET: u16 = 180;
/// Assign input cases separate observation keys around the reserved compilation range.
pub(super) fn input_key(index: u8) -> u16 {
    if index >= 19 {
        120 + u16::from(index - 19)
    } else {
        80 + u16::from(index)
    }
}
/// Identify cases that sample label wrapping and contrast.
fn label_probe(key: u16) -> bool {
    (2..=5).contains(&key) || (121..=125).contains(&key)
}
/// Target acquisition, label and pixel progress bars in track order.
const BAR_IDS: [&str; 3] = [
    "train.dataset.progress.acquisition.bar",
    "train.dataset.progress.labels.bar",
    "train.dataset.progress.pixels.bar",
];
/// Restrict layout capture to known dataset and disclosure controls.
const IDS: &[&str] = &[
    "integration.dataset.fixture",
    BAR_IDS[0],
    BAR_IDS[1],
    BAR_IDS[2],
    progress::AREA_ID,
    progress::WORK_ID,
    progress::TRACK_IDS[0],
    progress::TRACK_IDS[1],
    progress::TRACK_IDS[2],
    "train.dataset.progress.source.objects365v2",
    "train.dataset.benchmark_choices",
    "train.dataset.coconut_options",
    "train.dataset.splits",
    "train.dataset.compile_size",
    "train.dataset.benchmark_divider",
    "train.dataset.dimensions_divider",
    "train.dataset.benchmark_override",
    "train.dataset.benchmark.coconut",
    "train.dataset.benchmark.custom",
    "train.dataset.coconut.recover_dropped_masks",
    "train.dataset.source",
    "train.dataset.compile_dimensions",
    "diagnostics.toggle",
    "diagnostics.content",
    "train.dataset.validation.coconut",
    "train.dataset.validation.stock",
    "train.dataset.validation.coconut_stock",
    "train.dataset.validation.coconut.description",
    "train.dataset.validation.stock.description",
    "train.dataset.validation.coconut_stock.description",
];

/// Pair a measured widget rectangle with its visible text.
#[derive(Clone, Debug, Default)]
pub struct Row {
    /// Stable widget identity used to retrieve the row.
    pub id: &'static str,
    /// Logical layout rectangle after ancestor scrolling.
    pub bounds: Rectangle,
    /// Descendant labels accumulated in traversal order.
    pub text: String,
}
/// Capture the active dataset operation displayed by a particular draw.
#[derive(Clone, Debug)]
pub struct NativeFrame {
    /// Compile identity distinguishing separate attempts.
    pub generation: u64,
    /// Native state version paired with this progress sample.
    pub revision: u64,
    /// Current stage of the running compile.
    pub phase: DatasetCompilePhase,
    /// Work units already processed in this phase.
    pub completed: u64,
    /// Work unit count reported for the current phase.
    pub total: u64,
    /// Individual acquisition, label and pixel progress readings.
    pub tracks: DatasetCompileTracks,
}
impl NativeFrame {
    /// Extract active progress except while idle or cancelling.
    fn from_state(state: &ArtifactUiState) -> Option<Self> {
        (state.active
            && state.terminal.outcome != ArtifactTerminalOutcome::CancellationRequested
            && state.progress.phase != DatasetCompilePhase::Idle)
            .then(|| Self {
                generation: state.generation,
                revision: state.revision,
                phase: state.progress.phase,
                completed: state.progress.completed,
                total: state.progress.total,
                tracks: state.progress.tracks.clone(),
            })
    }
    /// Report phase and track counts with decimal identities preserved across JavaScript.
    fn report(&self, sink: &reporting::Sink) {
        // Decimal JSON preserves every native u64 bit through the JS reporter.
        sink.record(
            "integration.dataset_native_work",
            progress::WORK_ID,
            &format!(
                r#"{{"generation":{},"revision":{},"phase":{},"completed":{},"total":{}}}"#,
                self.generation, self.revision, self.phase as u8, self.completed, self.total
            ),
            [0.0; 4],
        );
        for (id, track) in progress::TRACK_IDS.into_iter().zip([
            &self.tracks.acquisition,
            &self.tracks.labels,
            &self.tracks.pixels,
        ]) {
            sink.record("integration.dataset_native_track", id,
                &format!(r#"{{"generation":{},"activity":{},"unit":{},"completed":{},"total":{},"known":{},"active":{},"complete":{},"invalidated":{}}}"#,
                    self.generation, track.activity as u8, track.unit as u8, track.completed, track.total,
                    track.totalknown, track.active, track.complete, track.invalidated), [0.0; 4]);
        }
    }
}

/// Collect dataset layout, paint and native progress evidence for one redraw.
#[derive(Clone, Debug, Default)]
pub struct Frame {
    /// Scenario checkpoint represented by this view.
    pub key: u16,
    /// Optional live progress paired with the compile observation.
    pub native: Option<NativeFrame>,
    /// Controls measured during widget traversal.
    pub rows: Vec<Row>,
    /// Bounded status-text measurements associated with their enclosing rows.
    statuses: Vec<(&'static str, crate::view::shared::status_text::Measurement)>,
    /// Page scroll translation in logical pixels.
    pub offset: Vector,
    /// Applied UI scale for conversion to browser coordinates.
    pub scale: f32,
    /// Visible intersection of the horizontal scroll container.
    pub viewport: Rectangle,
    /// Clipped area of the vertically scrollable page.
    pub page: Rectangle,
    /// Visible portion of the diagnostics toggle when present.
    pub disclosure: Option<Rectangle>,
    /// Text selected in the compiled training split editor.
    pub selected: Option<String>,
    /// Horizontal scroll displacement in logical pixels.
    pub horizontal: f32,
    /// Accumulated ancestor scroll at the benchmark choices.
    translation: Vector,
    /// Normalized outline RGBA followed by background, progress fill and track RGB.
    pub colors: [f32; 13],
    /// Actual paragraph metrics and clipping for sampled labels.
    paints: Vec<Paint>,
}
impl Frame {
    /// Borrow the first measured row matching a stable identifier.
    pub(super) fn row(&self, id: &str) -> Option<&Row> {
        self.rows.iter().find(|row| row.id == id)
    }
    /// Compare case, scroll geometry, clipping and ordered row positions.
    pub(super) fn same_geometry(&self, other: &Self) -> bool {
        self.key == other.key
            && self.offset == other.offset
            && self.viewport == other.viewport
            && self.page == other.page
            && self.disclosure == other.disclosure
            && self.horizontal == other.horizontal
            && self.rows.len() == other.rows.len()
            && self
                .rows
                .iter()
                .zip(&other.rows)
                .all(|(a, b)| a.id == b.id && a.bounds == b.bounds)
    }
    /// Require matching geometry, scale, translation, colors, label paint, status measurements and
    /// row text before reusing a capture.
    fn same_capture(&self, other: &Self) -> bool {
        self.same_geometry(other)
            && self.scale == other.scale
            && self.translation == other.translation
            && self.colors == other.colors
            && self.paints == other.paints
            && self.statuses == other.statuses
            && self
                .rows
                .iter()
                .zip(&other.rows)
                .all(|(a, b)| a.text == b.text)
    }
}
/// Maintain the current dataset fixture and its outstanding browser observation.
#[derive(Default)]
pub(super) struct State {
    /// Most recent measured dataset presentation.
    pub frame: Option<Frame>,
    /// Consecutive unchanged captures after the first observation.
    pub stable: u8,
    /// Saturating count of draws for the current key.
    pub frames: u16,
    /// Case key whose pixel check succeeded.
    pub pixels: Option<u16>,
    /// Outstanding capture sequence and expected frame key.
    pixel_pending: Option<(u64, u16)>,
    /// Allocate independent request identities even when resampling the same case.
    pixel_sequence: u64,
    /// Prevent repeating a completed or terminally failed measurement.
    pixel_finished: bool,
    /// Current request-lifetime case for replacement and cancellation checks.
    custody: u8,
    /// Optional local dataset snapshot used to render bounded progress cases.
    pub fixture: Option<ArtifactUiState>,
    /// Isolated disclosure state for exercising the diagnostics panel.
    pub diagnostics: crate::view::diagnostics::Component,
    /// Block further input until the browser reports delivery.
    pub input_pending: bool,
    /// Compiled training path saved before selection and replacement.
    pub input_original: String,
    /// Page viewport to restore after input and resizing.
    pub input_viewport: Rectangle,
    /// Benchmark choice saved for comparison after pointer gestures.
    pub input_selection: Option<BenchmarkDatasetSelection>,
    /// Path expected after replacing the selected substring.
    pub input_expected: String,
    /// Original pressed rectangle preserved while the containing page scrolls.
    pub pressed: Rectangle,
}
impl State {
    /// Count stable draws and sample after three repeats, preserving pending cancellation checks
    /// across geometry changes.
    pub fn observe(&mut self, frame: Frame) {
        let unchanged = self
            .frame
            .as_ref()
            .is_some_and(|old| old.same_capture(&frame));
        if self.frame.as_ref().is_none_or(|old| old.key != frame.key) {
            self.frames = 0;
        }
        if !unchanged {
            self.pixels = None;
            // Intentional geometry/owner custody retains only the terminal
            // handoff until the deferred rejection and restoration drain.
            if !matches!(self.custody, 4 | 5) {
                if let Some((request, _)) = self.pixel_pending.take() {
                    retire(request);
                }
            }
            self.pixel_finished = false;
        }
        self.frames = self.frames.saturating_add(1);
        self.stable = if unchanged {
            self.stable.saturating_add(1)
        } else {
            0
        };
        if (frame.key >= 200 || frame.key == 12 || label_probe(frame.key))
            && self.stable >= 3
            && self.pixel_pending.is_none()
            && !self.pixel_finished
        {
            self.pixel_sequence += 1;
            self.pixel_pending = Some((self.pixel_sequence, frame.key));
            sample(
                &frame,
                self.pixel_sequence,
                if self.custody <= 6 { self.custody } else { 0 },
                OBSERVATION_BUDGET.saturating_sub(self.frames),
            );
            if self.custody == 2 {
                // Supersession is same-key request custody, not product state.
                self.custody = 3;
                self.pixel_sequence += 1;
                self.pixel_pending = Some((self.pixel_sequence, frame.key));
                sample(
                    &frame,
                    self.pixel_sequence,
                    if self.custody <= 6 { self.custody } else { 0 },
                    OBSERVATION_BUDGET.saturating_sub(self.frames),
                );
            }
        }
        self.frame = Some(frame);
    }
    /// Only the current request can settle this observation. Invalidation needs
    /// fresh stable draws; a measured failure remains terminal for these facts.
    pub fn complete(&mut self, request: u64, key: u16, outcome: ProbeOutcome) -> bool {
        if self.pixel_pending != Some((request, key)) {
            return false;
        }
        self.pixel_pending = None;
        if matches!(self.custody, 4 | 5) && outcome != ProbeOutcome::Invalidated {
            self.pixel_finished = true;
            return true;
        }
        match outcome {
            ProbeOutcome::Invalidated => {
                if matches!(self.custody, 4 | 5) {
                    self.custody += 1;
                }
                self.stable = 0;
                false
            }
            ProbeOutcome::Observed(_, _) => {
                self.pixel_finished = true;
                self.pixels = Some(key);
                false
            }
            ProbeOutcome::Failed => {
                self.pixel_finished = true;
                true
            }
        }
    }
    /// Advance request-lifetime cases and return true once the final check completes.
    pub fn custody_complete(&mut self) -> bool {
        if self.custody >= 6 {
            self.custody = 7;
            return true;
        }
        self.custody = match self.custody {
            0 => 1,
            1 => 2,
            3 => 4,
            _ => return false,
        };
        self.pixels = None;
        self.pixel_finished = false;
        self.stable = 0;
        false
    }
    /// Match the case key after three consecutive repeats of its initial capture.
    pub fn settled(&self, key: u16) -> bool {
        self.frame.as_ref().is_some_and(|frame| frame.key == key) && self.stable >= 3
    }
    /// Apply one of nine progress states in sequence, initializing the local snapshot at each group
    /// boundary.
    pub fn install(&mut self, index: u8) {
        let state = self.fixture.get_or_insert_with(|| {
            application_snapshot_defaults()
                .unwrap()
                .into_iter()
                .find_map(|fact| match fact.value {
                    ApplicationSnapshot::Dataset(value) => Some(value),
                    _ => None,
                })
                .unwrap()
        });
        // Two bounded widths exercise wrapping without borrowing any domain state.
        if index % 9 == 0 {
            state.generation += 1;
            state.active = true;
            state.terminal.outcome = ArtifactTerminalOutcome::Idle;
            state.terminal.detail.clear();
            state.progress.phase = DatasetCompilePhase::Pixels;
            state.progress.completed = 1234;
            state.progress.total = 5678;
            state.progress.activity = "Preparing local fixture".into();
            state.progress.elapsedseconds = 1234;
            state.progress.remainingseconds = 5678;
            state.progress.throughputpersecond = 123;
            state.progress.projectedoutputbytes = 85 * 1024 * 1024 * 1024;
            state.progress.droppedinstances = 1234;
            state.progress.quarantinedimages = 12;
            for track in [
                &mut state.progress.tracks.acquisition,
                &mut state.progress.tracks.labels,
                &mut state.progress.tracks.pixels,
            ] {
                track.completed = 2345;
                track.total = 9876;
                track.totalknown = true;
                track.active = true;
                track.complete = false;
                track.activity = DatasetCompileActivity::Compiling;
            }
            state.progress.tracks.acquisition.totalknown = false;
            state.progress.tracks.acquisition.activity = DatasetCompileActivity::Acquiring;
            state.progress.tracks.labels.active = false;
            state.progress.tracks.labels.activity = DatasetCompileActivity::Preparing;
            state.progress.sources = vec![progress::fixtures::cached_source()];
        }
        match index % 9 {
            1 => {
                state.progress.activity.clear();
                state.progress.elapsedseconds = 0;
                state.progress.remainingseconds = 0;
                state.progress.throughputpersecond = 0;
                state.progress.projectedoutputbytes = 0;
                state.progress.droppedinstances = 0;
                state.progress.quarantinedimages = 0;
                let source = &mut state.progress.sources[0];
                progress::fixtures::resume_source(source);
                source.completedbytes = 4096;
                source.totalbytes = 0;
                source.completedimages = 0;
                source.totalimages = 0;
            }
            2 | 3 => {
                let source = &mut state.progress.sources[0];
                source.cachehit = true;
                source.complete = true;
                source.bytetotalknown = true;
                source.completedbytes = 85 * 1024 * 1024 * 1024;
                source.totalbytes = source.completedbytes;
                source.completedimages = 345491;
                source.totalimages = 345491;
                source.retrycount = 0;
                source.resumed = false;
                source.invalidatedimages = 0;
                source.transfer = None;
                state.progress.phase = if index % 9 == 2 {
                    DatasetCompilePhase::Syncing
                } else {
                    DatasetCompilePhase::Publishing
                };
                for track in [
                    &mut state.progress.tracks.acquisition,
                    &mut state.progress.tracks.labels,
                    &mut state.progress.tracks.pixels,
                ] {
                    track.completed = track.total;
                    track.totalknown = true;
                    track.complete = true;
                    track.active = false;
                    track.activity = DatasetCompileActivity::Complete;
                }
            }
            4 => state.terminal.outcome = ArtifactTerminalOutcome::CancellationRequested,
            5 => {
                state.active = false;
                state.terminal.outcome = ArtifactTerminalOutcome::Cancelled;
            }
            6 => {
                state.terminal.outcome = ArtifactTerminalOutcome::Failed;
                state.terminal.detail = "Local fixture publication failed".into();
            }
            7 => {
                state.terminal.outcome = ArtifactTerminalOutcome::Succeeded;
                state.terminal.detail = "Local fixture output".into();
            }
            8 => {
                // Retained late progress cannot reopen settled presentation.
                state.progress.activity = "Late progress must remain hidden".into();
                state.progress.completed = 1;
            }
            _ => {}
        }
    }
}

/// Measure dataset controls while preserving nested scroll and row context.
struct Capture {
    /// Accumulate layout and text observations for the current case.
    frame: Frame,
    /// Combined ancestor scrolling active for the current node.
    translation: Vector,
    /// Additional translation to apply on entering the next subtree.
    pending_translation: Vector,
    /// Intersection of visible ancestor scroll regions.
    clip: Option<Rectangle>,
    /// Clipping to apply when traversing the next scrollable child.
    pending_clip: Option<Rectangle>,
    /// Enclosing row receiving text and status measurements.
    row: Option<usize>,
    /// Captured container index awaiting traversal of its children.
    pending_row: Option<usize>,
}
impl Capture {
    /// Initialize an empty layout survey for one observation key.
    fn new(key: u16) -> Self {
        Self {
            frame: Frame {
                key,
                ..Frame::default()
            },
            translation: Vector::ZERO,
            pending_translation: Vector::ZERO,
            clip: None,
            pending_clip: None,
            row: None,
            pending_row: None,
        }
    }
    /// Subtract the active scroll displacement from a layout rectangle.
    fn translated(&self, bounds: Rectangle) -> Rectangle {
        Rectangle {
            x: bounds.x - self.translation.x,
            y: bounds.y - self.translation.y,
            ..bounds
        }
    }
}
impl widget::Operation for Capture {
    /// Apply child context temporarily and restore the parent after visiting descendants.
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
        let row = self.row;
        let translation = self.translation;
        let clip = self.clip;
        self.clip = self.pending_clip.take().or(clip);
        self.row = self.pending_row.take().or(row);
        self.translation += self.pending_translation;
        self.pending_translation = Vector::ZERO;
        operate(self);
        self.row = row;
        self.translation = translation;
        self.clip = clip;
    }
    /// Capture selected container bounds and restart row collection inside the fixture.
    fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
        self.pending_row = None;
        if id == Some(&widget::Id::from("integration.dataset.fixture")) {
            self.frame.rows.clear();
            self.frame.statuses.clear();
            self.row = None;
        }
        if id == Some(&widget::Id::from("train.dataset.benchmark_choices")) {
            self.frame.translation = self.translation;
        }
        if let Some(id) = IDS
            .iter()
            .find(|candidate| id == Some(&widget::Id::from(**candidate)))
        {
            let bounds = self.translated(bounds);
            if *id == "diagnostics.toggle" {
                self.frame.disclosure = self
                    .clip
                    .map_or(Some(bounds), |clip| bounds.intersection(&clip));
            }
            self.pending_row = Some(self.frame.rows.len());
            self.frame.rows.push(Row {
                id,
                bounds,
                text: String::new(),
            });
        }
    }
    /// Intersect scroll clips and record horizontal and page offsets.
    fn scrollable(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        _content: Rectangle,
        translation: Vector,
        _state: &mut dyn widget::operation::Scrollable,
    ) {
        let bounds = self.translated(bounds);
        let clip = self.clip.map_or(bounds, |clip| {
            clip.intersection(&bounds).unwrap_or_default()
        });
        self.pending_clip = Some(clip);
        if id == Some(&widget::Id::from(crate::view::PAGE_SCROLL_ID)) {
            self.frame.offset = translation;
            self.frame.page = clip;
        }
        if id == Some(&widget::Id::from(crate::view::HORIZONTAL_SCROLL_ID)) {
            self.frame.viewport = clip;
            self.frame.horizontal = translation.x;
        }
        self.pending_translation += translation;
    }
    /// Read text, selection and measured bounds from the compiled training path editor.
    fn field(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        field: widget::operation::Field<'_>,
    ) {
        if let widget::operation::Field::TextInput(state) = field
            && id
                == Some(&widget::Id::from(
                    constraint_workflowstrainrequesttraincompiledpath()
                        .stable_field_id
                        .to_string(),
                ))
        {
            self.frame.selected = state.selected_text();
            self.frame.rows.push(Row {
                id: "train.dataset.split.input",
                bounds: self.translated(bounds),
                text: state.text().into(),
            });
        }
    }
    /// Retain up to 64 status measurements associated with measured rows.
    fn custom(
        &mut self,
        _id: Option<&widget::Id>,
        _bounds: Rectangle,
        state: &mut dyn std::any::Any,
    ) {
        if let Some(index) = self.row
            && let Some(measurement) =
                state.downcast_ref::<crate::view::shared::status_text::Measurement>()
            && self.frame.statuses.len() < 64
        {
            self.frame
                .statuses
                .push((self.frame.rows[index].id, measurement.clone()));
        }
    }
    /// Accumulate row labels and identify split inference and overwrite controls.
    fn text(&mut self, _id: Option<&widget::Id>, bounds: Rectangle, text: &str) {
        if text == "Infer train/validation splits" {
            self.frame.rows.push(Row {
                id: crate::view::train::dataset::INFER_SPLITS_ID,
                bounds: self.translated(bounds),
                text: text.into(),
            });
        }
        if text == "Overwrite" {
            self.frame.rows.push(Row {
                id: "train.dataset.overwrite.observed",
                bounds: self.translated(bounds),
                text: text.into(),
            });
        }
        if let Some(index) = self.row {
            let row = &mut self.frame.rows[index];
            if !row.text.is_empty() {
                row.text.push('\n');
            }
            row.text.push_str(text);
        }
    }
}

/// Wrap the page with draw observation and an optional independently themed fixture.
pub(super) fn wrap<'a>(
    content: Element<'a, RootMessage>,
    reporting: &'a reporting::Owner,
    key: u16,
    fixture: Option<&ArtifactUiState>,
    width: f32,
    scale: f32,
    native: Option<&ArtifactUiState>,
) -> Element<'a, RootMessage> {
    let panel = fixture
        .map(|state| crate::studio::dataset_fixture::view(width, progress::view(Some(state))));
    let content = iced::widget::stack![content].extend(panel).into();
    let observed: Element<'a, RootMessage> = Element::new(Observed {
        content,
        reporting,
        key,
        scale,
        native: native
            .filter(|_| key == 100)
            .and_then(NativeFrame::from_state),
        frame: RefCell::new(Frame::default()),
        sent: Cell::new(false),
    });
    if fixture.is_some() {
        iced::widget::themer(Some(crate::fluent_theme::app_theme(key >= 218)), observed).into()
    } else {
        observed
    }
}
// Transparent observation boundaries preserve each child's tree and layout.
// The checkbox's private paragraph is observed through its actual label node;
// public text/radio paragraphs additionally expose the resolved font metrics.
/// Choose where a dataset control exposes its rendered label.
#[derive(Clone, Copy)]
pub(crate) enum TextKind {
    /// Read the radio option's resolved label paragraph.
    Radio,
    /// Measure the checkbox's nested label node.
    Checkbox,
    /// Read the explanatory paragraph directly from the text widget.
    Description,
}
/// Use the paragraph representation of the active Iced renderer.
type RenderParagraph = <iced::Renderer as iced::advanced::text::Renderer>::Paragraph;
/// Capture resolved typography and label bounds from an actual draw.
#[derive(Clone, Debug, PartialEq)]
struct Paint {
    /// Optional paragraph hint factor used during text layout.
    hint_factor: Option<f32>,
    /// Typeface selected by the renderer for this label.
    font: iced::Font,
    /// Resolved shaping method for the rendered text.
    shaping: iced::advanced::text::Shaping,
    /// Line-breaking policy applied by the label paragraph.
    wrapping: iced::advanced::text::Wrapping,
    /// Control identity joining paint evidence to measured rows.
    id: &'static str,
    /// Outer rectangle of the measured control.
    bounds: Rectangle,
    /// Rendered label rectangle within the control.
    label: Rectangle,
    /// Draw viewport restricting visible label pixels.
    clip: Rectangle,
    /// Resolved text size in logical pixels.
    size: f32,
    /// Absolute line height in logical pixels.
    line: f32,
}
/// Collect paragraph observations during the current thread's dataset draw.
#[derive(Default)]
struct Paints {
    /// Enable measurement only inside a requested draw.
    active: bool,
    /// At most nine label observations from that draw.
    rows: Vec<Paint>,
    /// Reusable paragraph for comparing reference text measurements.
    reference: iced::advanced::text::paragraph::Plain<RenderParagraph>,
}
thread_local! {
//// Keep transient paint observations local to the rendering thread.
static PAINTS: RefCell<Paints> = RefCell::new(Paints::default()); }
impl TextKind {
    /// Resolve supported label identities only while reporting is enabled.
    pub(crate) fn sample(self, id: Option<&str>) -> Option<&'static str> {
        if !super::reporting_enabled() {
            return None;
        }
        let id = id?;
        let matches = match self {
            Self::Radio => {
                id.starts_with("train.dataset.benchmark.")
                    || (id.starts_with("train.dataset.validation.")
                        && !id.ends_with(".description"))
            }
            Self::Checkbox => id == crate::view::train::RECOVER_DROPPED_MASKS_ID,
            Self::Description => id.ends_with(".description"),
        };
        matches.then(|| IDS.iter().copied().find(|&existing| existing == id))?
    }
}

/// Attach text observation for a selected control or pass through its original content.
pub(crate) fn observe_text<'a, M: 'a>(
    id: Option<&'static str>,
    kind: TextKind,
    content: impl Into<Element<'a, M>>,
) -> Element<'a, M> {
    let content = content.into();
    match id {
        Some(id) => Element::new(TextBoundary { id, kind, content }),
        None => content,
    }
}
/// Observe a rendered label while retaining the wrapped widget's state and layout.
struct TextBoundary<'a, M> {
    /// Stable name included with the resulting paragraph evidence.
    id: &'static str,
    /// Select the widget-specific path to the label.
    kind: TextKind,
    /// Child responsible for normal rendering and interaction.
    content: Element<'a, M>,
}
impl<M> Widget<M, Theme, iced::Renderer> for TextBoundary<'_, M> {
    /// Reuse the observed child's tree identity.
    fn tag(&self) -> widget::tree::Tag {
        self.content.as_widget().tag()
    }
    /// Initialize state using the actual label widget.
    fn state(&self) -> widget::tree::State {
        self.content.as_widget().state()
    }
    /// Reconcile the existing tree directly with the observed child.
    fn diff(&mut self, tree: &mut widget::Tree) {
        self.content.as_widget_mut().diff(tree);
    }
    /// Preserve the wrapped label's requested dimensions.
    fn size(&self) -> Size<Length> {
        self.content.as_widget().size()
    }
    /// Return the child's layout without adding a measurement node.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.content.as_widget_mut().layout(tree, renderer, limits)
    }
    // CLEANUP-IGNORE: Iced fixes this update signature. TextBoundary preserves the child's tree while the effect widget owns its own animation state.
    /// Deliver ordinary events to the child without intercepting input.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, M>,
        viewport: &Rectangle,
    ) {
        self.content
            .as_widget_mut()
            .update(tree, event, layout, cursor, renderer, shell, viewport);
    }
    // CLEANUP-IGNORE: Iced requires this draw signature; this observer measures the existing control's painted text.
    /// Draw the control and capture resolved label metrics while the sample is active.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.content
            .as_widget()
            .draw(tree, renderer, theme, style, layout, cursor, viewport);
        PAINTS.with_borrow_mut(|paints| {
            if !paints.active || paints.rows.len() >= 9 {
                return;
            }
            use iced::advanced::text::Paragraph as _;
            let (label, paragraph) = match self.kind {
                TextKind::Description => (
                    layout.bounds(),
                    tree.state
                        .downcast_ref::<widget::text::State<RenderParagraph>>()
                        .raw(),
                ),
                TextKind::Radio => (
                    layout.child(1).bounds(),
                    iced::widget::radio::label_paragraph::<RenderParagraph>(tree),
                ),
                TextKind::Checkbox => (
                    layout.child(0).child(1).bounds(),
                    iced::widget::checkbox::label_paragraph::<RenderParagraph>(tree),
                ),
            };
            paints.rows.push(Paint {
                hint_factor: paragraph.hint_factor(),
                font: paragraph.font(),
                shaping: paragraph.shaping(),
                wrapping: paragraph.wrapping(),
                id: self.id,
                bounds: layout.bounds(),
                label,
                clip: *viewport,
                size: paragraph.size().0,
                line: paragraph.line_height().to_absolute(paragraph.size()).0,
            });
        });
    }
    /// Expose the underlying widget to normal tree operations.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        if matches!(self.kind, TextKind::Description) {
            operation.container(Some(&widget::Id::from(self.id)), layout.bounds());
        }
        operation.traverse(&mut |operation| {
            self.content
                .as_widget_mut()
                .operate(tree, layout, renderer, operation)
        });
    }
    /// Let the measured control determine pointer feedback.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.content
            .as_widget()
            .mouse_interaction(tree, layout, cursor, viewport, renderer)
    }
    /// Preserve any overlay produced by the observed content.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, M, Theme, iced::Renderer>> {
        self.content
            .as_widget_mut()
            .overlay(tree, layout, renderer, viewport, translation)
    }
}

/// Pair widget-tree measurements with a single reported dataset draw.
struct Observed<'a> {
    /// Application content and optional stacked progress fixture.
    content: Element<'a, RootMessage>,
    /// Borrow the current scenario's reporting owner throughout this view.
    reporting: &'a reporting::Owner,
    /// Nonzero case selector enabling dataset-specific measurements.
    key: u16,
    /// UI scale associated with this widget's layout.
    scale: f32,
    /// Optional active compile sample for native progress checks.
    native: Option<NativeFrame>,
    /// Interior storage joining layout measurements to draw-time facts.
    frame: RefCell<Frame>,
    /// Suppress repeated delivery until a fresh redraw request.
    sent: Cell<bool>,
}
impl Widget<RootMessage, Theme, iced::Renderer> for Observed<'_> {
    /// Use the application's requested size for the observation wrapper.
    fn size(&self) -> Size<Length> {
        // CLEANUP-IGNORE: CPD crosses required size/diff/layout methods; this observer measures presentation while the modal wrapper owns foreground admission.
        self.content.as_widget().size()
    }
    /// Maintain the content as the sole child in the widget tree.
    fn diff(&mut self, tree: &mut widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }
    /// Measure active dataset controls after laying out the child.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let child = self
            .content
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits);
        if self.key != 0 && super::reporting_enabled() {
            let mut capture = Capture::new(self.key);
            self.content.as_widget_mut().operate(
                &mut tree.children[0],
                Layout::new(&child),
                renderer,
                &mut capture,
            );
            capture.frame.scale = self.scale;
            *self.frame.borrow_mut() = capture.frame;
        }
        layout::Node::with_children(child.size(), vec![child])
    }
    /// Forward events and refresh geometry on observed redraw requests.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, RootMessage>,
        viewport: &Rectangle,
    ) {
        let child = layout.children().next().unwrap();
        self.content.as_widget_mut().update(
            &mut tree.children[0],
            event,
            child,
            cursor,
            renderer,
            shell,
            viewport,
        );
        if self.key != 0
            && super::reporting_enabled()
            && matches!(
                event,
                Event::Window(iced::window::Event::RedrawRequested(_))
            )
        {
            let mut capture = Capture::new(self.key);
            self.content.as_widget_mut().operate(
                &mut tree.children[0],
                child,
                renderer,
                &mut capture,
            );
            capture.frame.scale = self.scale;
            *self.frame.borrow_mut() = capture.frame;
            self.sent.set(false);
        }
    }
    // CLEANUP-IGNORE: Iced requires this draw signature; this observer captures a scoped rendered frame.
    /// Collect paint, theme and native evidence before sending one scoped frame.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        let observing = self.key != 0 && super::reporting_enabled() && !self.sent.get();
        if observing {
            PAINTS.with_borrow_mut(|paints| {
                paints.active = true;
                paints.rows.clear();
            });
        }
        self.reporting.draw(theme, || {
            self.content.as_widget().draw(
                &tree.children[0],
                renderer,
                theme,
                style,
                layout.children().next().unwrap(),
                cursor,
                viewport,
            );
        });
        if observing {
            PAINTS.with_borrow_mut(|paints| paints.active = false);
        }
        #[cfg(target_arch = "wasm32")]
        if observing {
            let root = layout.bounds();
            if crate::presentation_surface::surface_trace_enabled() {
                crate::presentation_surface::emit_surface_trace(&format!(
                    "{{\"event\":\"iced.window.root_draw\",\"x\":{},\"y\":{},\"width\":{},\"height\":{},\"scale\":{}}}",
                    root.x, root.y, root.width, root.height, self.scale
                ));
            }
            if let Some(native) = &self.native {
                compile_root(
                    native.generation as f64,
                    native.revision as f64,
                    root.x.into(),
                    root.y.into(),
                    root.width.into(),
                    root.height.into(),
                    self.scale.into(),
                );
            }
        }
        if self.key != 0
            && super::reporting_enabled()
            && !self.sent.replace(true)
            && let Some(mut output) = probe::scenario_output()
        {
            let frame = self.frame.borrow();
            if frame.key != self.key {
                return;
            }
            reporting::emit(|sink| {
                for row in &frame.rows {
                    sink.record(
                        "integration.dataset_draw",
                        row.id,
                        &row.text,
                        [
                            f64::from(row.bounds.x),
                            f64::from(row.bounds.y),
                            f64::from(row.bounds.width),
                            f64::from(row.bounds.height),
                        ],
                    );
                }
                for (id, measurement) in &frame.statuses {
                    let normal = measurement.normal;
                    let line = iced::advanced::text::LineHeight::default()
                        .to_absolute(iced::Pixels(normal));
                    sink.record(
                        "integration.dataset_status_reference",
                        id,
                        "unfitted-line",
                        [
                            normal,
                            crate::fluent_theme::SECONDARY_TEXT_SIZE,
                            line.0,
                            0.5,
                        ]
                        .map(f64::from),
                    );
                    sink.record(
                        "integration.dataset_status_font",
                        id,
                        "one-line",
                        [
                            f64::from(measurement.size),
                            f64::from(measurement.normal),
                            f64::from(measurement.line),
                            f64::from(measurement.paragraph_height),
                        ],
                    );
                }
                sink.record(
                    "integration.dataset_viewport",
                    "dataset.presentation",
                    "actual-layout",
                    [
                        f64::from(frame.page.x),
                        f64::from(frame.page.y),
                        f64::from(frame.page.width),
                        f64::from(frame.page.height),
                    ],
                );
                PAINTS.with_borrow_mut(|paints| {
                    for paint in &paints.rows {
                        let rectangle = |rect: Rectangle| {
                            [
                                f64::from(rect.x - frame.translation.x),
                                f64::from(rect.y - frame.translation.y),
                                rect.width.into(),
                                rect.height.into(),
                            ]
                        };
                        sink.record(
                            "integration.dataset_paint",
                            paint.id,
                            "actual-draw",
                            rectangle(paint.bounds),
                        );
                        sink.record(
                            "integration.dataset_label",
                            paint.id,
                            "actual-label-layout",
                            rectangle(paint.label),
                        );
                        sink.record(
                            "integration.dataset_clip",
                            paint.id,
                            "draw-viewport",
                            rectangle(paint.clip),
                        );
                        sink.record(
                            "integration.dataset_font",
                            paint.id,
                            "resolved-paragraph",
                            [paint.size.into(), paint.line.into(), 0.0, 0.0],
                        );
                    }
                    // Re-shape the captured recovery caption with the actual small
                    // paragraph's resolved metrics. This distinguishes wrapped
                    // small text from an oversized font with a similar height.
                    let recovery = paints
                        .rows
                        .iter()
                        .find(|paint| paint.id == "train.dataset.coconut.recover_dropped_masks");
                    let small = paints
                        .rows
                        .iter()
                        .find(|paint| paint.id.ends_with(".description"));
                    if let (Some(recovery), Some(small), Some(caption)) = (
                        recovery,
                        small,
                        frame.row("train.dataset.coconut.recover_dropped_masks"),
                    ) {
                        paints.reference.update(iced::advanced::text::Text {
                            content: caption.text.as_str(),
                            bounds: Size::new(recovery.label.width + 0.1, f32::INFINITY),
                            size: small.size.into(),
                            line_height: iced::advanced::text::LineHeight::Absolute(
                                small.line.into(),
                            ),
                            font: small.font,
                            align_x: iced::advanced::text::Alignment::Default,
                            align_y: iced::alignment::Vertical::Top,
                            shaping: small.shaping,
                            // Inline descriptions receive pre-broken fragments. Exercise
                            // the checkbox's own wrapping with the description metrics.
                            wrapping: recovery.wrapping,
                            ellipsis: iced::advanced::text::Ellipsis::None,
                            hint_factor: small.hint_factor,
                        });
                        let measured = paints.reference.min_bounds();
                        sink.record(
                            "integration.dataset_label_reference",
                            recovery.id,
                            "resolved-small-paragraph",
                            [
                                f64::from(measured.width),
                                f64::from(measured.height),
                                f64::from(small.size),
                                f64::from(small.line),
                            ],
                        );
                    }
                });
                if let Some(native) = &self.native {
                    native.report(sink);
                }
                sink.record(
                    "integration.dataset_frame",
                    "dataset.presentation",
                    "actual-draw",
                    [
                        self.key.into(),
                        frame.horizontal.into(),
                        frame.offset.y.into(),
                        f64::from(u8::from(theme.is_dark())),
                    ],
                );
            });
            output.receipt = None;
            let mut drawn = frame.clone();
            drawn.native = self.native.clone();
            PAINTS.with_borrow(|paints| drawn.paints.clone_from(&paints.rows));
            let outline = crate::fluent_theme::container_card(theme).border.color;
            let palette = theme.tokens();
            let background = palette.neutral_background1;
            let fill = palette.compound_brand_background;
            let track = palette.neutral_background6;
            drawn.colors = [
                outline.r,
                outline.g,
                outline.b,
                outline.a,
                background.r,
                background.g,
                background.b,
                fill.r,
                fill.g,
                fill.b,
                track.r,
                track.g,
                track.b,
            ];
            output.send(Message::DatasetDrawn(drawn));
        }
    }
    /// Allow ordinary widget operations to reach the observed page.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.content.as_widget_mut().operate(
            &mut tree.children[0],
            layout.children().next().unwrap(),
            renderer,
            operation,
        );
    }
    // CLEANUP-IGNORE: Iced requires this trait signature; this wrapper maps its child layout differently from StatusText.
    /// Return the child's cursor behavior for its laid-out region.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.content.as_widget().mouse_interaction(
            &tree.children[0],
            layout.children().next().unwrap(),
            cursor,
            viewport,
            renderer,
        )
    }
    /// Forward overlay creation using the child's retained state and layout.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, RootMessage, Theme, iced::Renderer>> {
        self.content.as_widget_mut().overlay(
            &mut tree.children[0],
            layout.children().next().unwrap(),
            renderer,
            viewport,
            translation,
        )
    }
}

/// Retire a matching browser sample when its layout becomes obsolete.
fn retire(request: u64) {
    #[cfg(target_arch = "wasm32")]
    retire_js(request as f64);
    #[cfg(not(target_arch = "wasm32"))]
    let _ = request;
}

/// Package measured bounds, paint and remaining frame budget for scoped pixel readback.
#[cfg(target_arch = "wasm32")]
fn sample(frame: &Frame, request: u64, custody: u8, budget: u16) {
    let bounds = frame
        .row(progress::AREA_ID)
        .map_or(Rectangle::default(), |row| row.bounds);
    let Some(mut output) = probe::scenario_output() else {
        return;
    };
    output.receipt = None;
    let key = frame.key;
    let callback = super::pixel_checks::pixel_result_callback(move |outcome| {
        output.send(Message::DatasetPixels(request, key, outcome));
    });
    let mut rectangles: Vec<f64> = [
        "train.dataset.benchmark_divider",
        "train.dataset.dimensions_divider",
    ]
    .into_iter()
    .filter(|_| !label_probe(key))
    .filter_map(|id| frame.row(id))
    .flat_map(|row| {
        [
            row.bounds.x,
            row.bounds.y,
            row.bounds.width,
            row.bounds.height,
        ]
        .map(|value| f64::from(value * frame.scale))
    })
    .collect();
    let mut labels = Vec::new();
    let mut label_ids = String::new();
    if label_probe(key) {
        for paint in &frame.paints {
            if let Some(bounds) = paint
                .label
                .intersection(&paint.clip)
                .filter(|bounds| bounds.width >= 4.0 && bounds.height >= 4.0)
            {
                if !label_ids.is_empty() {
                    label_ids.push('\n');
                }
                label_ids.push_str(paint.id);
                labels.extend(
                    [
                        bounds.x - frame.translation.x,
                        bounds.y - frame.translation.y,
                        bounds.width,
                        bounds.height,
                        if super::widget_ops::contains_rectangle(paint.clip, paint.label) {
                            paint.line
                        } else {
                            0.0
                        },
                    ]
                    .map(|value| f64::from(value * frame.scale)),
                );
            }
        }
    }
    let mut bounds = [
        f64::from(bounds.x * frame.scale),
        f64::from(bounds.y * frame.scale),
        f64::from(bounds.width * frame.scale),
        f64::from(bounds.height * frame.scale),
    ];
    let mut tracks = Vec::new();
    if key >= 200 {
        for id in BAR_IDS {
            if let Some(row) = frame.row(id) {
                let rect = row.bounds;
                tracks.extend(
                    [rect.x, rect.y, rect.width, rect.height]
                        .map(|value| f64::from(value * frame.scale)),
                );
            }
        }
    }
    let mut colors = frame.colors.map(f64::from);
    sample_js(
        key,
        &bounds,
        &rectangles,
        &tracks,
        &colors,
        frame.scale.into(),
        &label_ids,
        &labels,
        &callback,
        request as f64,
        custody,
        budget,
    );
    if custody == 1 {
        // The FFI borrows ended. Volatile writes make the Release-build reuse
        // exercise observable without mutating through a live shared borrow.
        for value in bounds
            .iter_mut()
            .chain(&mut rectangles)
            .chain(&mut tracks)
            .chain(&mut colors)
            .chain(&mut labels)
        {
            unsafe {
                std::ptr::write_volatile(value, -1000.0);
            }
        }
        custody_js(1);
    } else if matches!(custody, 4 | 5) {
        custody_js(custody);
    }
}
/// Leave browser sampling inactive on native builds.
#[cfg(not(target_arch = "wasm32"))]
fn sample(_frame: &Frame, _request: u64, _custody: u8, _budget: u16) {}
#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
unsafe extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDatasetPixels)]
    //// Copy the borrowed measurements before returning and deliver the result through the
    //// request's scoped callback.
    fn sample_js(
        key: u16,
        bounds: &[f64],
        dividers: &[f64],
        tracks: &[f64],
        colors: &[f64],
        scale: f64,
        label_ids: &str,
        labels: &[f64],
        callback: &wasm_bindgen::JsValue,
        request: f64,
        custody: u8,
        budget: u16,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDatasetCustody)]
    //// Apply the selected browser capture-lifetime stimulus.
    fn custody_js(action: u8);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDatasetRetire)]
    //// Invalidate the pending browser capture with this request identity.
    fn retire_js(request: f64);
}

/// Scale logical control bounds and report browser delivery with the next input step.
#[cfg(target_arch = "wasm32")]
pub(super) fn input(action: u8, next: u8, bounds: Rectangle, scale: f32, value: &str) {
    let Some(mut output) = probe::scenario_output() else {
        return;
    };
    output.receipt = None;
    let callback = wasm_bindgen::closure::Closure::once_into_js(move |valid: bool| {
        output.send(Message::DatasetInputDelivered(next, valid));
    });
    input_js(
        action,
        &[
            f64::from(bounds.x * scale),
            f64::from(bounds.y * scale),
            f64::from(bounds.width * scale),
            f64::from(bounds.height * scale),
        ],
        value,
        &callback,
    );
}
/// Leave browser gesture dispatch inactive outside WebAssembly.
#[cfg(not(target_arch = "wasm32"))]
pub(super) fn input(_action: u8, _next: u8, _bounds: Rectangle, _scale: f32, _value: &str) {}
#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
unsafe extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDatasetInput)]
    //// Submit an action, CSS rectangle and optional edit value to the dataset driver.
    fn input_js(action: u8, bounds: &[f64], value: &str, callback: &wasm_bindgen::JsValue);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn stable(state: &mut State, frame: &Frame) -> (u64, u16) {
        for _ in 0..4 {
            state.observe(frame.clone());
        }
        state.pixel_pending.expect("one current capture")
    }

    #[test]
    fn dataset_callbacks_retain_scenario_and_request_ownership() {
        use crate::integration_control::{Phase, ProbeFixture};

        let mut fixture = ProbeFixture::new("retained");
        let controller = &mut fixture.controller;
        let generation = controller.driver.generation;
        let scoped = |generation, message| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(message),
        };
        controller.driver.phase = Phase::DatasetInput(0);
        controller.lifecycle.presentation.input_pending = true;
        let _ = controller.update(scoped(
            generation.wrapping_sub(1),
            Message::DatasetInputDelivered(1, true),
        ));
        assert_eq!(controller.driver.phase, Phase::DatasetInput(0));
        assert!(controller.lifecycle.presentation.input_pending);
        let _ = controller.update(scoped(generation, Message::DatasetInputDelivered(1, true)));
        assert_eq!(controller.driver.phase, Phase::DatasetInput(1));
        assert!(!controller.lifecycle.presentation.input_pending);

        controller.driver.phase = Phase::DatasetFixture(1);
        let frame = Frame {
            key: 201,
            ..Frame::default()
        };
        let request = stable(&mut controller.lifecycle.presentation, &frame);
        for (scope, request_id) in [
            (generation.wrapping_sub(1), request.0),
            (generation, request.0.wrapping_add(1)),
        ] {
            let _ = controller.update(scoped(
                scope,
                Message::DatasetPixels(request_id, request.1, ProbeOutcome::Failed),
            ));
            assert_eq!(controller.driver.phase, Phase::DatasetFixture(1));
            assert_eq!(
                controller.lifecycle.presentation.pixel_pending,
                Some(request)
            );
        }
        let _ = controller.update(scoped(
            generation,
            Message::DatasetPixels(request.0, request.1, ProbeOutcome::Observed(0, 0)),
        ));
        assert_eq!(controller.lifecycle.presentation.pixels, Some(frame.key));
        let _ = controller.update(scoped(
            generation,
            Message::DatasetPixels(request.0, request.1, ProbeOutcome::Failed),
        ));
        assert_eq!(controller.driver.phase, Phase::DatasetFixture(1));
        assert_eq!(controller.lifecycle.presentation.pixels, Some(frame.key));
    }

    #[test]
    fn capture_changes_retire_pending_and_successful_observations() {
        let original = Frame {
            key: 200,
            scale: 1.0,
            ..Frame::default()
        };
        for change in 0..10 {
            let mut state = State::default();
            let old = stable(&mut state, &original);
            let mut changed = original.clone();
            match change {
                0 => changed.scale = 2.0,
                1 => changed.colors[0] = 0.5,
                2 => changed.page.width = 100.0,
                3 => changed.translation.y = 10.0,
                4 => changed.offset.y = 10.0,
                5 => changed.key += 1,
                6 => changed.rows.push(Row {
                    id: "test",
                    text: "new".into(),
                    ..Row::default()
                }),
                9 => changed.viewport.width = 480.0,
                _ => changed.paints.push(Paint {
                    hint_factor: None,
                    font: iced::Font::default(),
                    shaping: iced::advanced::text::Shaping::default(),
                    wrapping: iced::advanced::text::Wrapping::default(),
                    id: "test",
                    bounds: Rectangle::default(),
                    label: Rectangle::default(),
                    clip: Rectangle {
                        width: change as f32,
                        ..Rectangle::default()
                    },
                    size: 12.0,
                    line: 14.0,
                }),
            }
            state.observe(changed.clone());
            assert!(state.pixel_pending.is_none());
            assert!(!state.complete(old.0, old.1, ProbeOutcome::Failed));
            let current = stable(&mut state, &changed);
            assert_ne!(old, current);
            assert!(!state.complete(old.0, old.1, ProbeOutcome::Observed(0, 0)));
            assert_eq!(state.pixel_pending, Some(current));
            assert!(!state.complete(current.0, current.1, ProbeOutcome::Observed(0, 0)));
            assert_eq!(state.pixels, Some(changed.key));
            assert!(!state.complete(current.0, current.1, ProbeOutcome::Failed));
            assert_eq!(state.pixels, Some(changed.key));
            state.observe(changed);
            assert!(state.pixel_pending.is_none());
            state.observe(original.clone());
            assert_eq!(state.pixels, None);
        }
    }

    #[test]
    fn packaged_custody_preserves_fixture_key_and_rejects_superseded_completion() {
        let mut state = State::default();
        let frame = Frame {
            key: 200,
            ..Frame::default()
        };
        let initial = stable(&mut state, &frame);
        assert!(!state.complete(initial.0, 200, ProbeOutcome::Observed(0, 0)));
        assert!(!state.custody_complete());
        let copied = stable(&mut state, &frame);
        assert_eq!(state.custody, 1);
        assert!(!state.complete(copied.0, 200, ProbeOutcome::Observed(0, 0)));
        assert!(!state.custody_complete());
        let replacement = stable(&mut state, &frame);
        assert_eq!(state.custody, 3);
        assert!(!state.complete(replacement.0 - 1, 200, ProbeOutcome::Failed));
        assert_eq!(state.pixel_pending, Some(replacement));
        assert!(!state.complete(replacement.0, 200, ProbeOutcome::Observed(0, 0)));
        assert!(!state.custody_complete());
        for stage in [4, 5] {
            let request = stable(&mut state, &frame);
            assert_eq!(state.custody, stage);
            assert!(!state.complete(request.0, 200, ProbeOutcome::Invalidated));
            assert_eq!(state.pixels, None);
        }
        let current = stable(&mut state, &frame);
        assert!(!state.complete(current.0, 200, ProbeOutcome::Observed(0, 0)));
        assert!(state.custody_complete());
        assert_eq!(state.pixels, Some(200));
        assert_eq!(state.custody, 7);
    }

    #[test]
    fn invalidation_rearms_after_fresh_draws_but_failure_is_terminal() {
        let mut state = State::default();
        let frame = Frame {
            key: 200,
            ..Frame::default()
        };
        let request = stable(&mut state, &frame);
        let frames = state.frames;
        assert!(!state.complete(request.0, request.1, ProbeOutcome::Invalidated));
        assert_eq!(state.stable, 0);
        for _ in 0..2 {
            state.observe(frame.clone());
        }
        assert!(state.pixel_pending.is_none());
        state.observe(frame.clone());
        let next = state.pixel_pending.unwrap();
        assert!(next.0 > request.0);
        assert_eq!(state.frames, frames + 3);
        assert!(!state.complete(request.0, request.1, ProbeOutcome::Invalidated));
        assert_eq!(state.pixel_pending, Some(next));
        assert!(state.complete(next.0, next.1, ProbeOutcome::Failed));
        assert!(!state.complete(next.0, next.1, ProbeOutcome::Observed(0, 0)));
        for _ in 0..4 {
            state.observe(frame.clone());
        }
        assert!(state.pixel_pending.is_none());
        assert_eq!(state.pixels, None);
    }
}
