//! Effect-only integration reporting. Payloads enter here before collection.
pub(crate) mod rendered;
use super::lifecycle::{
    BENCHMARK_OVERRIDE, COMPILE_DATASET, DATASET_BROWSE, TRAIN_MODEL_CARD, advanced_layout_field,
};
use super::retained::EXPLORE_OPEN;
use crate::generated::FeatureId;
#[cfg(test)]
use crate::integration_control::initialize_reporting;
use crate::integration_control::pixel_checks::sampleable_presentation;
use crate::integration_control::probe::current_receipt;
use crate::integration_control::{
    Driver, EXPLORE_GALLERY, EXPLORE_UPSCALE_ACTIONS, Phase, probe, reporting_enabled, retained,
};
use crate::view::{aspect_ratio, explore};
use crate::view_model::ApplicationModel;
use iced::Rectangle;
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use std::cell::RefCell;

/// Evaluate event details only when integration reporting is enabled.
macro_rules! record {
    ($event:expr, $control:expr, $detail:expr, $fields:expr $(,)?) => {
        $crate::integration_control::reporting::emit(|sink| {
            sink.record($event, $control, $detail, $fields)
        })
    };
}
pub(super) use record;

/// Only the opt-in acceptance observer sees presentation facts. It cannot
/// change execution, widget identity, redraw scheduling, or GPU resource custody.
pub(crate) fn primary_action_draw(draw: crate::view::shared::effect::ButtonDraw<'_>) {
    if !reporting_enabled() {
        return;
    }
    let crate::view::shared::effect::ButtonDraw {
        id,
        label,
        active,
        dark,
        phase,
        bounds,
        viewport,
        scale,
        radius,
        width,
        blue,
        style,
    } = draw;
    rendered::primary(style);
    let Some((control, _)) = id.rsplit_once('.') else {
        return;
    };
    #[cfg(target_arch = "wasm32")]
    {
        let Some(iced::Background::Color(core)) = style.background else {
            return;
        };
        let token = primary_action_js(
            control,
            label,
            active,
            dark,
            &[
                f64::from(bounds.x),
                f64::from(bounds.y),
                f64::from(bounds.width),
                f64::from(bounds.height),
                f64::from(viewport.x),
                f64::from(viewport.y),
                f64::from(viewport.width),
                f64::from(viewport.height),
                f64::from(scale),
                f64::from(phase),
                f64::from(blue.r),
                f64::from(blue.g),
                f64::from(blue.b),
                f64::from(style.border.width),
                f64::from(core.r),
                f64::from(core.g),
                f64::from(core.b),
                f64::from(radius),
                f64::from(width),
                f64::from(style.border.color.r),
                f64::from(style.border.color.g),
                f64::from(style.border.color.b),
                f64::from(style.text_color.r),
                f64::from(style.text_color.g),
                f64::from(style.text_color.b),
            ],
        );
        if token != 0
            && let Some(mut output) = probe::scenario_output()
        {
            output.receipt = None;
            output.send(super::Message::PrimaryActionMeasure {
                control: control.to_owned(),
                token,
            });
        }
    }
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (
        control, label, active, dark, phase, bounds, viewport, scale, radius, width, blue, style,
    );
}

/// Return four measured rectangles to the browser for resampling or pixel confirmation.
pub(super) fn primary_action_measured(control: String, token: u32, bounds: [Rectangle; 4]) {
    if !reporting_enabled() {
        return;
    }
    #[cfg(target_arch = "wasm32")]
    if let Some(mut output) = probe::scenario_output() {
        output.receipt = None;
        let completed_control = control.clone();
        let completed =
            wasm_bindgen::closure::Closure::once_into_js(move |outcome: String, active: bool| {
                match outcome.as_str() {
                    "measure" => output.send(super::Message::PrimaryActionMeasure {
                        control: completed_control,
                        token,
                    }),
                    "observed" => output.send(super::Message::PrimaryActionPixels {
                        control: completed_control,
                        active,
                        token,
                    }),
                    _ => {}
                }
            });
        let facts = bounds.map(|r| {
            [
                f64::from(r.x),
                f64::from(r.y),
                f64::from(r.width),
                f64::from(r.height),
            ]
        });
        primary_action_measured_js(&control, token, facts.as_flattened(), &completed);
    }
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (control, token, bounds);
}

/// Measure the current benchmark controls to distinguish absent choices from previously drawn ones.
pub(super) fn benchmark_visibility(
    index: usize,
    enabled: bool,
    dataset: crate::generated::BenchmarkDatasetVariant,
    revision: u64,
) -> iced::Task<crate::message::Message> {
    if !reporting_enabled() {
        return iced::Task::none();
    }
    use crate::view::train;
    let validation = enabled && dataset == crate::generated::BenchmarkDatasetVariant::Coconut;
    iced::Task::batch(
        [
            (train::BENCHMARK_CUSTOM_ID, enabled),
            (train::BENCHMARK_COCONUT_ID, enabled),
            (train::COCONUT_VALIDATION_ID, validation),
            (train::STOCK_VALIDATION_ID, validation),
            (train::COCONUT_STOCK_ID, validation),
        ]
        .into_iter()
        .map(move |(control, expected)| {
            super::widget_ops::measure_control(control.into()).then(move |bounds| {
                emit(|sink| {
                    let present = bounds.is_some_and(|bounds| {
                        bounds.target.width > 0.0 && bounds.target.height > 0.0
                    });
                    sink.record(
                        "integration.benchmark_visibility",
                        control,
                        "current-tree",
                        [
                            index as f64,
                            expected as u8 as f64,
                            present as u8 as f64,
                            revision as f64,
                        ],
                    );
                });
                iced::Task::none()
            })
        }),
    )
}

/// Notify browser sampling of the active page identity and input scale.
pub(super) fn primary_page(page: FeatureId, scale: f32) {
    if !reporting_enabled() {
        return;
    }
    #[cfg(target_arch = "wasm32")]
    primary_page_js(crate::view::navigation::stable_id(page), f64::from(scale));
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (page, scale);
}

/// Require active reporting and consume the matching browser token once, skipping token validation
/// on native builds.
pub(super) fn primary_action_current(control: &str, token: u32) -> bool {
    if !reporting_enabled() {
        return false;
    }
    #[cfg(target_arch = "wasm32")]
    {
        primary_action_current_js(control, token)
    }
    #[cfg(not(target_arch = "wasm32"))]
    {
        let _ = (control, token);
        true
    }
}

/// Record both loss chart axis ranges at the named interaction stage.
pub(super) fn chart_view(stage: &str, view: &crate::view::metrics::ChartView) {
    record!(
        "integration.chart_view",
        "train.metrics.chart.Loss",
        stage,
        [
            view.ranges[0][0],
            view.ranges[0][1],
            view.ranges[1][0],
            view.ranges[1][1],
        ],
    );
}

/// Count finite points and nondegenerate adjacent segments, reporting the first and last finite
/// points when available.
pub(crate) fn metric_projection(label: &str, positions: &[[f64; 2]]) {
    emit(|sink| {
        let finite = |point: &[f64; 2]| point.iter().all(|value| value.is_finite());
        let points = positions.iter().filter(|point| finite(point)).count();
        let segments = positions
            .windows(2)
            .filter(|pair| finite(&pair[0]) && finite(&pair[1]) && pair[0] != pair[1])
            .count();
        if let (Some(first), Some(last)) = (
            positions.iter().find(|p| finite(p)),
            positions.iter().rfind(|p| finite(p)),
        ) {
            sink.record(
                "integration.metric_values",
                "train.metrics.plot",
                label,
                [first[0], first[1], last[0], last[1]],
            );
        }
        sink.record(
            "integration.metric_projection",
            "train.metrics.plot",
            label,
            [points as f64, segments as f64, positions.len() as f64, 0.0],
        );
    });
}

/// Geometry and timing captured together when painting the workspace counter.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct FpsEvidence {
    /// Rectangle occupied by the displayed counter.
    pub bounds: Rectangle,
    /// Visible workspace used to check the counter's top and right margins.
    pub clip: Rectangle,
    /// Select the expected contrast for the active theme.
    pub dark: bool,
    /// Number of frames represented by the displayed rate.
    pub frames: u64,
    /// Duration of the meter sample in seconds.
    pub seconds: f64,
}

/// Record displayed rate text, frame count, elapsed seconds and corner offsets.
pub(super) fn workspace_fps(
    control: &'static str,
    meter: &crate::workspace_fps::Meter,
    evidence: FpsEvidence,
) {
    record!(
        "integration.workspace_fps",
        control,
        meter.text(),
        [
            evidence.frames as f64,
            evidence.seconds,
            f64::from(
                evidence.clip.x + evidence.clip.width - evidence.bounds.x - evidence.bounds.width,
            ),
            f64::from(evidence.bounds.y - evidence.clip.y),
        ],
    );
}

/// Hold optional observation state independently of the application model.
pub(super) struct Owner {
    /// Allocate mutable evidence only for a reporting session.
    state: RefCell<Option<Box<State>>>,
}

/// Find a primary action through anonymous wrappers and translate its frame and label with the
/// button.
struct PrimaryActionBounds {
    /// Identify the enclosing action frame by stable widget ID.
    frame_id: Id,
    /// Remember the authored frame rectangle before scroll translation.
    frame: Option<Rectangle>,
    /// First matching start, stop or save button with its original bounds.
    child: Option<(Id, Rectangle)>,
    /// Union of nonempty text bounds inside the chosen action.
    label: Option<Rectangle>,
    /// Limit label collection to descendants of the button.
    inside: bool,
}

impl Operation<[Rectangle; 4]> for PrimaryActionBounds {
    /// Capture the frame and match its verb by qualified widget identity.
    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        let Some(id) = id else {
            return;
        };
        if id == &self.frame_id {
            self.frame = Some(bounds);
        } else if self.frame.is_some()
            && self.child.is_none()
            && let Some((frame, "start" | "stop" | "save")) = id.to_string().rsplit_once('.')
            && frame == self.frame_id.to_string()
        {
            self.child = Some((id.clone(), bounds));
        }
    }

    /// Preserve ancestry while visiting the button subtree and stop after collecting its label.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation<[Rectangle; 4]>)) {
        if self.label.is_none() || self.inside {
            let parent = self.inside;
            self.inside |= self.child.is_some();
            visit(self);
            self.inside = parent;
        }
    }

    /// Extend the label rectangle for each nonempty button text fragment.
    fn text(&mut self, _: Option<&Id>, bounds: Rectangle, content: &str) {
        if self.inside && !content.is_empty() {
            self.label = Some(self.label.map_or(bounds, |label| label.union(&bounds)));
        }
    }

    /// Return translated frame, button, viewport and label or empty geometry if lookup fails.
    fn finish(&self) -> Outcome<[Rectangle; 4]> {
        let (Some(frame), Some((button_id, button)), Some(label)) =
            (self.frame, &self.child, self.label)
        else {
            return Outcome::Some(Default::default());
        };
        let origin = button.position();
        let find = crate::view::shared::scroll::FindControl::new(button_id.clone());
        Outcome::Chain(Box::new(widget::operation::map(find, move |bounds| {
            bounds.map_or_else(Default::default, |bounds| {
                let translation = bounds.target.position() - origin;
                [
                    frame + translation,
                    bounds.target,
                    bounds.viewport().unwrap_or_default(),
                    label + translation,
                ]
            })
        })))
    }
}

impl Owner {
    /// Create an observer with storage only when reporting is active.
    pub(super) fn new() -> Self {
        Self {
            state: RefCell::new(reporting_enabled().then(Box::default)),
        }
    }

    /// Run the callback under a mutable state borrow if observation is available.
    pub(super) fn observe(&self, observe: impl FnOnce(&mut State)) {
        emit(|_| {
            if let Some(state) = self.state.borrow_mut().as_mut() {
                observe(state);
            }
        });
    }

    /// Update the token for a known action or enqueue a new action if one of six slots remains.
    pub(super) fn measure_primary(&self, control: String, token: u32) {
        self.observe(|state| {
            if let Some(slot) = state
                .primary_measurements
                .iter_mut()
                .find(|slot| slot.as_ref().is_some_and(|(id, _)| id == &control))
            {
                *slot = Some((control, token));
            } else if let Some(slot) = state
                .primary_measurements
                .iter_mut()
                .find(|slot| slot.is_none())
            {
                *slot = Some((control, token));
            }
        });
    }

    /// Drain queued requests into generation-scoped widget tasks, returning nothing for an empty
    /// queue.
    pub(super) fn primary_measurements(
        &self,
        generation: u64,
    ) -> Option<iced::Task<crate::message::Message>> {
        if !reporting_enabled() {
            return None;
        }
        let mut state = self.state.borrow_mut();
        let state = state.as_mut()?;
        if state.primary_measurements.iter().all(Option::is_none) {
            return None;
        }
        Some(iced::Task::batch(
            state
                .primary_measurements
                .iter_mut()
                .filter_map(Option::take)
                .map(|(control, token)| {
                    widget::operate(PrimaryActionBounds {
                        frame_id: control.clone().into(),
                        frame: None,
                        child: None,
                        label: None,
                        inside: false,
                    })
                    .map(move |bounds| {
                        crate::message::Message::Integration(super::Message::Scoped {
                            generation,
                            receipt: None,
                            message: Box::new(super::Message::PrimaryActionMeasured {
                                control: control.clone(),
                                token,
                                bounds,
                            }),
                        })
                    })
                }),
        ))
    }

    #[cfg(test)]
    pub(super) fn state_is_absent(&self) -> bool {
        self.state.borrow().is_none()
    }
}

/// Per-session history used to bound diagnostics and pending measurements.
#[derive(Default)]
pub(crate) struct State {
    /// Suppress consecutive reports of the same driver phase.
    reported_phase: Option<Phase>,
    /// Queue at most six distinct primary actions with their latest browser tokens.
    primary_measurements: [Option<(String, u32)>; 6],
    /// Highest Explore snapshot revision reported so far.
    explore_snapshot_revision: u64,
    /// Deduplicate offered images by source instance, metadata revision and frame revision.
    explore_image_identity: Option<(u32, u64, u64)>,
    /// Last snapshot revision for which gallery reopening progress was recorded.
    reopen_wait_revision: u64,
    /// Limit placeholder evidence to one event per scroll interval.
    scroll_placeholder_reported: bool,
    /// Pair measured widget locations with their resolved paint.
    rendered: rendered::Observations,
}

/// Skip even constructing the event payload when reporting is disabled.
pub(super) fn emit(payload: impl FnOnce(&Sink)) {
    if reporting_enabled() {
        payload(&SINK);
    }
}

/// Record the controller's upscale blocker alongside actual native, viewer and browser evidence.
pub(super) fn upscale_settlement(
    driver: &Driver,
    retained: &retained::State,
    probes: &probe::Requests,
    model: &ApplicationModel,
    frame: Option<crate::presentation_surface::FrameReady>,
    blocker: &'static str,
) {
    emit(|sink| {
        let kernel = match driver.phase {
            Phase::AwaitUpscale { kernel, .. } => kernel,
            Phase::AwaitNext(_) | Phase::AwaitPrevious(_) => 0,
            _ => return,
        };
        let native = model.upscale_snapshot.as_ref();
        let derived = crate::presentation_surface::metadata::offered::<
            crate::generated::UpscaleImageMetadata,
        >();
        let input = crate::presentation_surface::metadata::offered::<
            crate::generated::ExploreImageMetadata,
        >();
        let observed = retained.upscale_observation();
        // Read only real frontiers here. The controller reports the branch that
        // blocked; reporting neither repeats its predicates nor settles work.
        sink.record(
            "integration.upscale_settlement",
            EXPLORE_UPSCALE_ACTIONS[kernel],
            &format!(
                "blocked={blocker}; phase={:?}; foreground={:?}; viewed_frame={:?}; native(revision,busy,ready,kernel,frame)={:?}; presentation(completed,publication,ready,browser_sample)={:?}; received={frame:?}; displayed_kernel={:?}; drawn={:?}; probe_current={:?}; probe_pending={:?}; probe_pixels={:?}; button={:?}; repeat(revision,observed)={:?}; requested={:?}; native_input={:?}; native_pending={:?}; native_method={:?}; explore(mode,selected,requested_selection,frame,document)={:?}; navigation(mutable,annotation_open,current_upscale,sample_baseline)={:?}",
                driver.phase,
                model.foreground_visual(),
                model.viewed_explore_frame(),
                native.map(|state| (
                    state.revision,
                    state.busy,
                    state.ready,
                    state.kernel,
                    derived.as_ref().map(|image| &image.frame),
                )),
                frame.and_then(|frame| crate::presentation_surface::metadata::product(frame)
                    .map(|product| (product, frame.presentation_revision))),
                model.displayed_upscale_kernel(),
                probes.draws().viewer,
                current_receipt(explore::DETAIL_WORKSPACE_ID),
                (*probes.upscale_pending()),
                observed.pixels,
                observed.button,
                observed.repeat,
                model.requested_upscale,
                derived.as_ref().map(|image| &image.input),
                native.and_then(|state| state.pending.as_ref()),
                native.and_then(|state| state.methods.get(kernel)),
                model.explore.snapshot.as_ref().map(|state| (
                    state.mode,
                    state.selectedimage,
                    model.explore.requested_selection,
                    input.as_ref().map(|image| &image.frame),
                    input.as_ref().map(|image| &image.document),
                )),
                (
                    model.explore_mutation_available(),
                    model.annotation_open_available(),
                    model.current_upscale().is_some(),
                    probes.annotation_observation().sample_baseline,
                ),
            ),
            [
                native.map_or(0.0, |state| state.revision as f64),
                derived.as_ref().map_or(0.0, |image| image.frame.revision as f64),
                crate::presentation_surface::retained_surface().and_then(|surface| surface.frame)
                    .map_or(0.0, |frame| frame.presentation_revision as f64),
                frame.map_or(0.0, |value| value.presentation_revision as f64),
            ],
        );
    });
}

/// Trace the source kind, revision and crop submitted to annotation from screen capture.
pub(super) fn screen_annotation_open(request: &crate::generated::AnnotationOpen) {
    emit(|sink| {
        let kind = format!("{:?}", request.source.source.kind);
        let revision = request.source.revision.to_string();
        let crop = &request.crop;
        sink.record(
            "integration.screen.annotation_open",
            &kind,
            &revision,
            [crop.x, crop.y, crop.width, crop.height].map(f64::from),
        );
    });
}

/// Restricted destination for opt-in integration evidence.
pub(super) struct Sink {
    /// Keep construction of the reporting destination inside this module.
    _private: (),
}
/// Share the stateless event destination across enabled reporting calls.
const SINK: Sink = Sink { _private: () };
/// Preserve integer precision alongside measured values in a four-field event.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) enum ReportFields {
    /// Send all four values as floating-point observations.
    Measurements(
        /// Ordered measurements interpreted by the event's consumer.
        [f64; 4],
    ),
    /// Use the integer transport for four exact values.
    Integers(
        /// Four unsigned fields preserved without floating-point conversion.
        [u64; 4],
    ),
    /// Combine two exact identifiers with two measured quantities.
    MeasuredPair(
        /// Identity fields preceding the floating-point values.
        [u64; 2],
        /// Measured values following the two identifiers.
        [f64; 2],
    ),
}

impl From<[f64; 4]> for ReportFields {
    /// Select the continuous measurement transport for a floating-point array.
    fn from(values: [f64; 4]) -> Self {
        Self::Measurements(values)
    }
}

impl From<[u64; 4]> for ReportFields {
    /// Preserve all bits when converting an unsigned event tuple.
    fn from(values: [u64; 4]) -> Self {
        Self::Integers(values)
    }
}

impl From<([u64; 2], [f64; 2])> for ReportFields {
    /// Keep identifiers separate from measurements when constructing a mixed event.
    fn from((identities, measurements): ([u64; 2], [f64; 2])) -> Self {
        Self::MeasuredPair(identities, measurements)
    }
}

impl Sink {
    /// Dispatch typed fields to the matching browser sink or bounded test capture.
    pub(super) fn record(
        &self,
        event: &str,
        control: &str,
        detail: &str,
        fields: impl Into<ReportFields>,
    ) {
        let values = fields.into();
        #[cfg(target_arch = "wasm32")]
        match values {
            ReportFields::Measurements([a, b, c, d]) => {
                report_js(event, control, detail, a, b, c, d);
            }
            ReportFields::Integers([a, b, c, d]) => {
                super::completed_ids_js(event, control, detail, a, b, c, d);
            }
            ReportFields::MeasuredPair([a, b], [c, d]) => {
                report_measurements_js(event, control, detail, a, b, c, d);
            }
        }
        #[cfg(test)]
        RECORDS.with(|records| {
            if let Some(records) = records.borrow_mut().as_mut() {
                assert!(records.len() < 4096, "bounded test record capture");
                records.push((event.into(), control.into(), detail.into(), values));
            }
        });
        #[cfg(all(not(target_arch = "wasm32"), not(test)))]
        let _ = (event, control, detail, values);
    }
}

#[cfg(test)]
thread_local! {
    static STYLES: RefCell<Option<Vec<(String, String, [f64; 4], Rectangle, Vec<[f64; 4]>)>>> = const { RefCell::new(None) };
    static RECORDS: RefCell<Option<Vec<(String, String, String, ReportFields)>>> = const { RefCell::new(None) };
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPrimaryAction)]
    //// Submit button geometry, animation and palette data and obtain a measurement token when
    //// requested.
    fn primary_action_js(
        control: &str,
        label: &str,
        active: bool,
        dark: bool,
        facts: &[f64],
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPrimaryActionMeasured)]
    //// Check the current button layout against a pending browser token and notify its callback.
    fn primary_action_measured_js(
        control: &str,
        token: u32,
        bounds: &[f64],
        completed: &wasm_bindgen::JsValue,
    );

    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPrimaryPage)]
    //// Update the browser's primary action context when page or scale changes.
    fn primary_page_js(control: &str, scale: f64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPrimaryActionCurrent)]
    //// Consume the matching browser observation once for this action and token.
    fn primary_action_current_js(control: &str, token: u32) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReport)]
    //// Forward four floating-point event values to browser reporting.
    fn report_js(event: &str, control: &str, detail: &str, a: f64, b: f64, c: f64, d: f64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReport)]
    //// Report two exact integers beside two continuous values through the browser bridge.
    fn report_measurements_js(
        event: &str,
        control: &str,
        detail: &str,
        a: u64,
        b: u64,
        c: f64,
        d: f64,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationRenderedStyle)]
    //// Submit RGBA, dimensions and optional checkbox evidence from the actual paint.
    fn rendered_style_js(
        control: &str,
        semantic: &str,
        red: f64,
        green: f64,
        blue: f64,
        alpha: f64,
        width: f64,
        height: f64,
        checkbox: &[f64],
        indicator: &[f64],
    );
}

/// Flatten resolved control and indicator facts for browser style inspection.
fn report_rendered_control_style(
    control: &str,
    semantic: &str,
    color: [f64; 4],
    bounds: Rectangle,
    checkbox: &[[f64; 4]],
    indicator: &[f64],
) {
    #[cfg(target_arch = "wasm32")]
    rendered_style_js(
        control,
        semantic,
        color[0],
        color[1],
        color[2],
        color[3],
        f64::from(bounds.width),
        f64::from(bounds.height),
        checkbox.as_flattened(),
        indicator,
    );
    #[cfg(test)]
    STYLES.with(|styles| {
        if let Some(styles) = styles.borrow_mut().as_mut() {
            assert!(styles.len() < 64, "bounded test style capture");
            styles.push((
                control.into(),
                semantic.into(),
                color,
                bounds,
                checkbox.to_vec(),
            ));
        }
    });
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (control, semantic, color, bounds, checkbox, indicator);
}

/// Record the placement of one advanced training field with its exercise stage.
fn report_advanced_field(control: &str, detail: &str, bounds: Rectangle) {
    SINK.record(
        "integration.advanced_field",
        control,
        detail,
        [
            f64::from(bounds.x),
            f64::from(bounds.y),
            f64::from(bounds.width),
            f64::from(bounds.height),
        ],
    );
}

impl State {
    /// Trace navigation, Explore, GPU edits and relevant advanced training messages before
    /// dispatch.
    pub(super) fn observe_workspace_message(
        &self,
        message: &crate::view::router::Message,
        active: FeatureId,
        phase: &Phase,
    ) {
        if let crate::view::router::Message::Navigation(feature) = message {
            SINK.record(
                "integration.navigation_message",
                crate::view::navigation::stable_id(*feature),
                crate::view::navigation::label(active),
                [0.0; 4],
            );
        }
        if matches!(
            phase,
            Phase::AwaitAdvancedNumericDraft(_) | Phase::AwaitAdvancedNumericSnapshot(_)
        ) && matches!(
            message,
            crate::view::router::Message::Train(crate::view::train::Message::Advanced(_))
        ) {
            SINK.record(
                "integration.advanced_message",
                "",
                &format!("{message:?}"),
                [0.0; 4],
            );
        }
        if let crate::view::router::Message::Explore(message) = message {
            SINK.record(
                "integration.explore_message",
                "",
                &format!("{message:?}"),
                [0.0; 4],
            );
        }
        let gpu = match message {
            crate::view::router::Message::Train(crate::view::train::Message::Gpu(message)) => {
                Some((FeatureId::Train, message))
            }
            crate::view::router::Message::Validate(crate::view::validate::Message::Gpu(
                message,
            )) => Some((FeatureId::Validate, message)),
            crate::view::router::Message::Predict(crate::view::predict::Message::Gpu(message)) => {
                Some((FeatureId::Predict, message))
            }
            crate::view::router::Message::Export(crate::view::export::Message::Gpu(message)) => {
                Some((FeatureId::Export, message))
            }
            _ => None,
        };
        if let Some((feature, crate::view::workflow::gpu::Message::Device(device))) = gpu {
            SINK.record(
                "integration.workflow_gpu_edit",
                crate::view::navigation::label(feature),
                "received",
                [f64::from(*device), 0.0, 0.0, 0.0],
            );
        }
    }
    /// Pair a requested destination with the page active after navigation.
    pub fn observe_navigation_outcome(&self, selected: FeatureId, active: FeatureId) {
        SINK.record(
            "integration.navigation_outcome",
            crate::view::navigation::stable_id(selected),
            crate::view::navigation::label(active),
            [0.0; 4],
        );
    }
    /// Record whether the authoritative route agrees with the displayed page.
    pub fn observe_authoritative_route(
        &self,
        source: &'static str,
        authoritative: FeatureId,
        active: FeatureId,
    ) {
        SINK.record(
            "integration.route_state",
            crate::view::navigation::stable_id(authoritative),
            source,
            [
                if authoritative == active { 1.0 } else { 0.0 },
                0.0,
                0.0,
                0.0,
            ],
        );
    }
    /// Describe submitted settings paths or the current reasons a flush is waiting.
    pub fn observe_settings_flush(
        &self,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        request: Option<&crate::generated::SettingsUpdateRequest>,
    ) {
        SINK.record(
            "integration.settings_flush",
            if request.is_some() {
                "submit"
            } else {
                "waiting"
            },
            &format!(
                "pending={} local_edits={} deferred={} available={:?} training={:?} fields={:?}",
                model.has_pending(crate::generated::ApplicationIntentEndpoint::SettingsUpdate),
                settings.has_local_edits(),
                settings.has_deferred_flush(),
                model.execution_edit_submission_availability(),
                model
                    .workflow
                    .training
                    .as_ref()
                    .map(|state| (state.activity, state.local.active)),
                request.map(|request| request
                    .updates
                    .iter()
                    .map(|update| update.path.as_str())
                    .collect::<Vec<_>>()),
            ),
            [
                model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision) as f64,
                request.map_or(0, |request| request.updates.len()) as f64,
                0.0,
                0.0,
            ],
        );
    }
    /// Associate an endpoint and lifecycle stage with the intent's correlation identifier.
    pub fn observe_intent(
        &self,
        stage: &str,
        endpoint: crate::generated::ApplicationIntentEndpoint,
        correlation: u64,
    ) {
        SINK.record(
            "integration.intent",
            &correlation.to_string(),
            &format!("{stage} {endpoint:?}"),
            [0.0; 4],
        );
    }
    /// Compare an incoming frame's arena and content extent with the available surface.
    pub fn observe_native_frame(
        &self,
        frame: crate::presentation_surface::FrameReady,
        surface: Option<crate::presentation_surface::Surface>,
    ) {
        let matching_surface = surface.is_some_and(|candidate| {
            candidate.high == frame.high
                && candidate.low == frame.low
                && frame.content_width <= candidate.width
                && frame.content_height <= candidate.height
        });
        SINK.record(
            "integration.native_frame",
            "presentation.surface",
            if matching_surface {
                "accepted"
            } else if surface.is_some() {
                "rejected"
            } else {
                "surface-missing"
            },
            [
                frame.content_sequence as f64,
                frame.presentation_revision as f64,
                0.0,
                if matching_surface { 1.0 } else { 0.0 },
            ],
        );
    }
    /// Record whether the Explore open intent reached submission.
    pub fn observe_explore_open_submission(&self, submitted: bool) {
        SINK.record(
            "integration.explore_open_submission",
            EXPLORE_OPEN,
            if submitted { "submitted" } else { "rejected" },
            [0.0; 4],
        );
    }
    /// Report gallery measurement readiness with dataset, revision, column and match counts.
    pub fn observe_explore_open_layout(
        &self,
        measured: bool,
        snapshot: Option<&crate::generated::ExploreSnapshot>,
        columns: u32,
    ) {
        SINK.record(
            "integration.explore_open_layout",
            EXPLORE_GALLERY,
            if measured {
                "measured"
            } else {
                "waiting-for-measurement"
            },
            [
                snapshot.map_or(0.0, |value| value.dataset.identity as f64),
                snapshot.map_or(0.0, |value| value.revision as f64),
                columns as f64,
                snapshot.map_or(0.0, |value| value.order.matchingcount as f64),
            ],
        );
    }
    /// Trace requested ordering and lower bound with draft and mutation preconditions.
    pub fn observe_explore_filter_request(
        &self,
        request: &crate::generated::ExploreFilterUpdate,
        snapshot: Option<&crate::generated::ExploreSnapshot>,
        local_edits: bool,
        mutation_available: bool,
    ) {
        let detail = if local_edits {
            "rejected-local-edits"
        } else if !mutation_available {
            "rejected-unavailable"
        } else {
            "preconditions-accepted"
        };
        let state = snapshot.map_or(0.0, |value| {
            (u8::from(value.ready)
                | (u8::from(value.busy) << 1)
                | (u8::from(value.cancellationrequested) << 2)) as f64
        });
        SINK.record(
            "integration.explore_filter_request",
            if request.filter.order == crate::generated::ExploreOrder::Shuffled {
                "shuffled"
            } else {
                "sequential"
            },
            detail,
            [
                snapshot.map_or(0.0, |value| value.revision as f64),
                request.filter.minimumcompiledindex as f64,
                state,
                if mutation_available { 1.0 } else { 0.0 },
            ],
        );
    }
    /// Distinguish a submitted filter update from one rejected at dispatch.
    pub fn observe_explore_filter_submission(&self, submitted: bool) {
        SINK.record(
            "integration.explore_filter_submission",
            "explore.UpdateFilter",
            if submitted { "submitted" } else { "rejected" },
            [0.0; 4],
        );
    }
    /// Report current filter values and readiness flags or an absent snapshot at the named stage.
    pub fn observe_explore_filter_settlement(
        &self,
        source: &'static str,
        snapshot: Option<&crate::generated::ExploreSnapshot>,
        mutation_available: bool,
    ) {
        let Some(snapshot) = snapshot else {
            SINK.record(
                "integration.explore_filter_settlement",
                source,
                "snapshot-unavailable",
                [0.0; 4],
            );
            return;
        };
        let state = (u8::from(snapshot.ready)
            | (u8::from(snapshot.busy) << 1)
            | (u8::from(snapshot.cancellationrequested) << 2)) as f64;
        SINK.record(
            "integration.explore_filter_settlement",
            source,
            if snapshot.filter.order == crate::generated::ExploreOrder::Shuffled {
                "shuffled"
            } else {
                "sequential"
            },
            [
                snapshot.revision as f64,
                snapshot.filter.minimumcompiledindex as f64,
                state,
                if mutation_available { 1.0 } else { 0.0 },
            ],
        );
    }
    /// Capture edit and availability state when opening Explore is requested.
    pub fn observe_explore_open_request(&self, local_edits: bool, open_available: bool) {
        SINK.record(
            "integration.explore_open_request",
            EXPLORE_OPEN,
            "received",
            [
                if local_edits { 1.0 } else { 0.0 },
                if open_available { 1.0 } else { 0.0 },
                0.0,
                0.0,
            ],
        );
    }
    /// Report changes to enabled phases with their deadline class.
    pub(super) fn phase_progress(&mut self, phase: &Phase) {
        if matches!(*phase, Phase::Disabled) {
            return;
        }
        if self.reported_phase.as_ref() == Some(phase) {
            return;
        }
        SINK.record(
            "integration.phase_progress",
            phase.deadline_class().symbol(),
            &format!("{phase:?}"),
            [0.0; 4],
        );
        self.reported_phase = Some(phase.clone());
    }
    /// Emit advancing Explore settings and changed image metadata, including gallery slot order.
    pub(super) fn explore_snapshot(
        &mut self,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
    ) {
        if let Some(snapshot) = model.explore.snapshot.as_ref()
            && snapshot.revision > self.explore_snapshot_revision
        {
            self.explore_snapshot_revision = snapshot.revision;
            let aspect = aspect_ratio::selected(settings.draft.as_ref());
            SINK.record(
                "integration.explore_state",
                if snapshot.mode == crate::generated::ExploreMode::Detail {
                    explore::DETAIL_WORKSPACE_ID
                } else {
                    EXPLORE_GALLERY
                },
                if snapshot.augmentation.enabled {
                    "augmentation-enabled"
                } else {
                    "augmentation-disabled"
                },
                [
                    snapshot.revision as f64,
                    snapshot.augmentation.seed as f64,
                    if snapshot.detail.showoriginaldimensions {
                        1.0
                    } else {
                        0.0
                    },
                    f64::from(aspect_ratio::presentation(aspect).height_factor),
                ],
            );
        }
        let Some(image) = crate::presentation_surface::metadata::offered::<
            crate::generated::ExploreImageMetadata,
        >() else {
            return;
        };
        let identity = (
            image.frame.source.instance,
            image.revision,
            image.frame.revision,
        );
        if self.explore_image_identity == Some(identity) {
            return;
        }
        self.explore_image_identity = Some(identity);
        SINK.record(
            "integration.explore_frame",
            explore::DETAIL_WORKSPACE_ID,
            if image.detail.showoriginaldimensions {
                "original"
            } else {
                "padded"
            },
            [
                image.frame.revision as f64,
                image.frame.extent.width as f64,
                image.frame.extent.height as f64,
                image.selectedimage.map_or(-1.0, f64::from),
            ],
        );
        if image.mode == crate::generated::ExploreMode::Gallery {
            for (slot, compiled_index) in image.order.visibleindices.iter().copied().enumerate() {
                SINK.record(
                    "integration.explore_slot",
                    EXPLORE_GALLERY,
                    "current",
                    [
                        image.revision,
                        image.frame.revision,
                        slot as u64,
                        u64::from(compiled_index),
                    ],
                );
            }
        }
    }
    /// Report control geometry and any phase-specific placement of advanced settings.
    pub(super) fn located(&self, phase: &Phase, control: &str, bounds: Rectangle) {
        SINK.record(
            "integration.control_bounds",
            control,
            match phase {
                Phase::CompileProgress | Phase::CompileActionWithProgress => "compile-placement",
                _ => "",
            },
            [
                f64::from(bounds.x),
                f64::from(bounds.y),
                f64::from(bounds.width),
                f64::from(bounds.height),
            ],
        );
        match *phase {
            Phase::AdvancedField(index) => {
                report_advanced_field(control, &format!("fixed-{index}"), bounds)
            }
            Phase::AdvancedAssignment => report_advanced_field(control, "assignment", bounds),
            Phase::AdvancedMatchFree(index) => {
                report_advanced_field(control, &format!("match-free-{index}"), bounds)
            }
            Phase::AdvancedDenoisingToggle => report_advanced_field(control, "dn-toggle", bounds),
            Phase::AdvancedDenoising(index) => {
                report_advanced_field(control, &format!("dn-{index}"), bounds)
            }
            Phase::AdvancedLayout(index) => {
                report_advanced_field(control, &advanced_layout_field(index).1, bounds)
            }
            _ => {}
        }
    }
    /// Allow the next scroll to report its first placeholder.
    pub(super) fn reset_scroll(&mut self) {
        self.scroll_placeholder_reported = false;
    }
    /// Record the first visible incomplete gallery state for the current scroll interval.
    pub(super) fn scroll_placeholder(&mut self, snapshot: &crate::generated::ExploreSnapshot) {
        if !self.scroll_placeholder_reported {
            self.scroll_placeholder_reported = true;
            SINK.record(
                "integration.explore_scroll_placeholder",
                EXPLORE_GALLERY,
                "newest-without-wait-all",
                [
                    snapshot.revision as f64,
                    crate::presentation_surface::metadata::offered::<
                        crate::generated::ExploreImageMetadata,
                    >()
                    .map_or(0, |image| image.frame.revision) as f64,
                    snapshot.viewport.firstrow as f64,
                    snapshot.order.visibleindices.len() as f64,
                ],
            );
        }
    }
    /// Report readiness or the first unmet gallery reopening condition once per advancing snapshot.
    pub(super) fn reopen_wait(
        &mut self,
        frame: Option<crate::presentation_surface::FrameReady>,
        snapshot: &crate::generated::ExploreSnapshot,
        revision: u64,
        frame_revision: u64,
        selection_grid_present: bool,
        gallery_drawn: Option<(u64, u64)>,
    ) {
        let offered_revision = crate::presentation_surface::metadata::offered::<
            crate::generated::ExploreImageMetadata,
        >()
        .map_or(0, |image| image.frame.revision);
        if snapshot.revision > self.reopen_wait_revision {
            let sampleable = sampleable_presentation(
                frame,
                crate::generated::PresentationSourceKind::Explore,
                offered_revision,
            );
            let blocker = if !snapshot.ready {
                "snapshot-not-ready"
            } else if snapshot.busy {
                "snapshot-busy"
            } else if snapshot.revision <= revision {
                "snapshot-revision"
            } else if offered_revision <= frame_revision {
                "frame-revision"
            } else if snapshot.gallery.generation == 0 {
                "gallery-generation"
            } else if snapshot.gallery.slots.len() != snapshot.order.visibleindices.len() {
                "slot-cardinality"
            } else if snapshot.gallery.slots.iter().any(|ready| !*ready) {
                "slot-readiness"
            } else if !selection_grid_present {
                "selection-grid"
            } else if snapshot.viewport.columns == 0 || snapshot.viewport.rowcount == 0 {
                "viewport"
            } else if sampleable.is_none() {
                "sampleable-presentation"
            } else if gallery_drawn.is_none_or(|(presentation, source)| {
                source != offered_revision
                    || frame.is_none_or(|frame| frame.presentation_revision != presentation)
            }) {
                "physical-gallery-draw"
            } else {
                "ready"
            };
            SINK.record(
                "integration.explore_reopen_wait",
                EXPLORE_OPEN,
                blocker,
                [
                    snapshot.revision as f64,
                    offered_revision as f64,
                    snapshot.gallery.generation as f64,
                    snapshot
                        .gallery
                        .slots
                        .iter()
                        .filter(|ready| **ready)
                        .count() as f64,
                ],
            );
            self.reopen_wait_revision = snapshot.revision;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{Capture, STYLES};
    use crate::generated::FeatureId;
    use crate::generated::{ExploreMode, ExploreOrder, IntegrationControlKind};
    use crate::integration_control::lifecycle::{BENCHMARK_OVERRIDE, TRAIN_MODEL_CARD};
    use crate::integration_control::retained::EXPLORE_OPEN;
    use crate::integration_control::{
        COMPLETION_WITHOUT_INPUT, Controller, EXPLORE_GALLERY, Message, Phase,
    };
    use crate::view::{aspect_ratio, explore};
    use iced::Rectangle;
    use std::cell::Cell;

    #[test]
    fn benchmark_visibility_gates_tasks_and_measures_current_presence_and_absence() {
        use crate::generated::BenchmarkDatasetVariant::{CocoCustom, Coconut};
        use crate::view::train;
        use iced::advanced::widget::Id;
        use iced::futures::StreamExt;

        let controls = [
            train::BENCHMARK_CUSTOM_ID,
            train::BENCHMARK_COCONUT_ID,
            train::COCONUT_VALIDATION_ID,
            train::STOCK_VALIDATION_ID,
            train::COCONUT_STOCK_ID,
        ];
        for reporting in [false, true] {
            let capture = Capture::new(reporting);
            let driver = Controller::new(
                true,
                false,
                String::new(),
                String::new(),
                String::new(),
                "quiet".into(),
            );
            assert!(driver.driver.running());
            for (enabled, dataset, present_count) in [
                (true, Coconut, 5),
                (true, CocoCustom, 2),
                (false, Coconut, 0),
                // Deliberately inconsistent tree: evidence must measure it,
                // rather than manufacture presence from the selection.
                (true, Coconut, 1),
            ] {
                let task = super::benchmark_visibility(4, enabled, dataset, 73);
                let actions = iced_runtime::task::into_stream(task);
                if !reporting {
                    assert!(actions.is_none());
                    assert!(capture.records().is_empty());
                    continue;
                }
                let mut actions = actions.unwrap();
                let mut measurements = 0;
                while let Some(action) = iced::futures::executor::block_on(actions.next()) {
                    let iced_runtime::Action::Widget(mut operation) = action else {
                        panic!("passive visibility must schedule only widget measurements");
                    };
                    // Exercise the real measurement operation with this current
                    // tree's containers, including missing controls.
                    operation.traverse(&mut |operation| {
                        for control in &controls[..present_count] {
                            operation.container(
                                Some(&Id::from(*control)),
                                Rectangle::new(iced::Point::ORIGIN, iced::Size::new(80.0, 24.0)),
                            );
                        }
                    });
                    let _ = operation.finish();
                    measurements += 1;
                }
                assert_eq!(measurements, 5);
                let records = capture.records();
                assert_eq!(records.len(), 5);
                for (position, control) in controls.iter().enumerate() {
                    let matching = records
                        .iter()
                        .filter(|record| record.1 == *control)
                        .collect::<Vec<_>>();
                    assert_eq!(matching.len(), 1);
                    let record = matching[0];
                    assert_eq!(record.0, "integration.benchmark_visibility");
                    assert_eq!(record.2, "current-tree");
                    let expected = enabled && (position < 2 || dataset == Coconut);
                    assert_eq!(
                        record.3,
                        [
                            4.0,
                            expected as u8 as f64,
                            (position < present_count) as u8 as f64,
                            73.0
                        ],
                    );
                }
            }
        }
    }

    #[test]
    fn snapshot_conflict_reporting_projects_fields_and_retains_installed_state() {
        let capture = Capture::new(true);
        let mut model = crate::view_model::test_support::bootstrapped();
        let installed = model.explore.snapshot.as_mut().unwrap();
        installed.revision = 11;
        let installed = installed.clone();
        let mut incoming = installed.clone();
        incoming.renderpending = !incoming.renderpending;
        for multiple_fields in [false, true] {
            if multiple_fields {
                incoming.busy = !incoming.busy;
                incoming.selectedimage = Some(7);
                incoming.order.visibleindices.push(7);
            }
            model.reduce_event(crate::generated::ApplicationEvent::ExploreExploreChanged(
                crate::generated::ExploreChanged {
                    snapshot: incoming.clone(),
                },
            ));
            assert_eq!(model.explore.snapshot.as_ref(), Some(&installed));
            assert_eq!(
                model.notices.latest().unwrap().detail,
                "inconsistent Explore snapshot observation revision"
            );
            assert_eq!(
                capture.records(),
                vec![(
                    "integration.snapshot_conflict".into(),
                    "Explore".into(),
                    if multiple_fields {
                        "busy,renderpending,order,selectedimage"
                    } else {
                        "renderpending"
                    }
                    .into(),
                    [11.0, 0.0, 0.0, 0.0],
                )]
            );
        }
    }

    fn draw_controls(
        owner: &super::Owner,
        renderer: &mut iced::Renderer,
        dark: bool,
        fill: Option<iced::Color>,
    ) {
        use crate::view::{navigation, train, workflow};
        use iced::advanced::{mouse, renderer as render};
        use iced::widget::{button, column};
        let model = crate::view_model::test_support::bootstrapped();
        let settings = crate::view::settings::installed_settings_model();
        let train = settings.draft.as_ref().map(|draft| &draft.workflows.train);
        let weights = workflow::model_card::Component::default();
        let mut open = super::rendered::observe_button(
            button("Open").id(EXPLORE_OPEN).focusable().on_press(()),
            EXPLORE_OPEN,
            crate::fluent_theme::button_primary,
        );
        if let Some(color) = fill {
            let sample = super::rendered::ButtonSample::for_id(Some(EXPLORE_OPEN)).unwrap();
            open = open.focus_visible_style(sample.observe(move |theme, status| {
                let mut style = crate::fluent_theme::button_primary(theme, status);
                style.background = Some(color.into());
                style
            }));
        }
        let controls = column![
            navigation::view(FeatureId::Train, model.typography(), 1100.0).map(|_| ()),
            workflow::primary_action(FeatureId::Train, false, Some(()), None),
            train::dataset::view(train, &model, true).map(|_| ()),
            weights.view(weights.state(&model, &settings)).map(|_| ()),
            open,
            train::dataset::options(train, &model, true, true).map(|_| ()),
        ];
        let mut ui = iced_runtime::UserInterface::build(
            controls,
            iced::Size::new(1100.0, 2600.0),
            Default::default(),
            renderer,
        );
        if fill.is_some() {
            ui.operate(
                renderer,
                &mut iced::advanced::widget::operation::focusable::focus(EXPLORE_OPEN.into()),
            );
        }
        let cursor = mouse::Cursor::Unavailable;
        ui.update(
            &iced::window::Headless,
            &iced_runtime::core::shell::Waker::noop(),
            &[(
                iced::Event::Window(iced::window::Event::RedrawRequested(
                    iced::time::Instant::now(),
                )),
                cursor,
            )],
            cursor,
            renderer,
            &mut Vec::new(),
        );
        let theme = crate::fluent_theme::app_theme(dark);
        owner.draw(&theme, || {
            ui.draw(renderer, &theme, &render::Style::default(), cursor);
        });
        let mut copy = super::rendered::model_copy();
        ui.operate(renderer, &mut copy);
        let _ = iced::advanced::widget::Operation::finish(&copy);
    }

    #[test]
    fn controller_reporting_is_lazy_and_preserves_snapshot_phase_and_style_records() {
        let mut renderer = crate::test_support::widgets::renderer();
        for enabled in [false, true] {
            let capture = Capture::new(enabled);
            let mut driver = Controller::new(
                true,
                false,
                "source".into(),
                "compiled".into(),
                "512".into(),
                String::new(),
            );
            let (mut model, frame) = crate::view_model::test_support::explore_presentation();
            model.window_width = 1280;
            model.window_height = 720;
            let snapshot = model.explore.snapshot.as_mut().unwrap();
            snapshot.mode = ExploreMode::Gallery;
            snapshot.revision = 11;
            snapshot.augmentation.enabled = true;
            snapshot.augmentation.seed = 73;
            snapshot.detail.showoriginaldimensions = false;
            snapshot.order.visibleindices =
                (0..crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY).collect();
            snapshot.gallery.slots = vec![true; snapshot.order.visibleindices.len()];
            snapshot.viewport.columns = 16;
            snapshot.viewport.rowcount =
                crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY.div_ceil(16);
            snapshot.viewport.extent.width = 640;
            snapshot.viewport.extent.height = snapshot.viewport.rowcount * 40;
            crate::view_model::test_support::gallery_layout(snapshot);
            let image = crate::view_model::test_support::gallery_image(snapshot);
            let frame = crate::presentation_surface::FrameReady {
                content_width: image.frame.extent.width,
                content_height: image.frame.extent.height,
                ..frame
            };
            let surface = crate::view_model::test_support::physical_surface(frame);
            crate::presentation_surface::reset_test_releases();
            crate::presentation_surface::metadata::install_explore(frame, &image);
            let settings = crate::view::settings::SettingsModel::default();
            let router = crate::view::router::Router::default();
            drop(driver.advance(
                &model,
                &settings,
                1.5,
                &router,
                FeatureId::Explore,
                Some(surface),
                false,
            ));
            assert_eq!(driver.driver.phase, Phase::SettingsOpen);
            assert_eq!(driver.driver.input_scale, 1.5);
            assert!(driver.widgets.location_pending());
            driver.driver.report_phase_progress();
            driver.driver.report_phase_progress();
            let records = capture.records();
            if enabled {
                let aspect = aspect_ratio::selected(settings.draft.as_ref());
                assert_eq!(
                    records[0],
                    (
                        "integration.phase_progress".into(),
                        "startup".into(),
                        "AwaitBootstrap".into(),
                        [0.0; 4]
                    )
                );
                assert_eq!(
                    records[1],
                    (
                        "integration.explore_state".into(),
                        EXPLORE_GALLERY.into(),
                        "augmentation-enabled".into(),
                        [
                            11.0,
                            73.0,
                            0.0,
                            f64::from(aspect_ratio::presentation(aspect).height_factor)
                        ]
                    )
                );
                assert_eq!(
                    records[2],
                    (
                        "integration.explore_frame".into(),
                        explore::DETAIL_WORKSPACE_ID.into(),
                        "padded".into(),
                        [
                            1.0,
                            f64::from(image.frame.extent.width),
                            f64::from(image.frame.extent.height),
                            0.0
                        ]
                    )
                );
                let count = crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY as usize;
                for slot in 0..count {
                    assert_eq!(
                        records[3 + slot],
                        (
                            "integration.explore_slot".into(),
                            EXPLORE_GALLERY.into(),
                            "current".into(),
                            [11.0, 1.0, slot as f64, slot as f64]
                        )
                    );
                }
                assert_eq!(
                    records[count + 3],
                    (
                        "integration.bootstrap".into(),
                        "".into(),
                        "typed-bootstrap".into(),
                        [1280.0, 720.0, 0.0, 0.0]
                    )
                );
                assert_eq!(
                    records[count + 4],
                    (
                        "integration.phase_progress".into(),
                        driver.driver.phase.deadline_class().symbol().into(),
                        "SettingsOpen".into(),
                        [0.0; 4]
                    )
                );
                assert_eq!(records.len(), count + 5);
            } else {
                assert!(records.is_empty());
                assert!(driver.driver.reporting.state_is_absent());
            }

            // Bootstrap has no paint evidence. The ordinary controls and
            // generated model header supply it when they are actually drawn.
            draw_controls(&driver.driver.reporting, &mut renderer, false, None);
            let records = capture.records();
            if enabled {
                assert_eq!(records.len(), 2);
                let (event, control, detail, [navigation, card, action, resolved]) = &records[0];
                assert_eq!(event, "integration.fluent_shell");
                assert_eq!(control, "navigation");
                assert_eq!(detail, "light");
                assert!(
                    [navigation, card, action]
                        .into_iter()
                        .all(|w| w.is_finite() && *w >= 0.0)
                );
                assert_eq!(*resolved, 1.0);
                assert_eq!(
                    records[1],
                    (
                        "integration.model_copy".into(),
                        TRAIN_MODEL_CARD.into(),
                        "Model".into(),
                        [1.0, 0.0, 0.0, 0.0]
                    )
                );
            } else {
                assert!(records.is_empty());
            }
            let source = (1u64 << 53) + 5;
            let presentation = source + 4;
            crate::integration_control::report_surface_container(
                EXPLORE_GALLERY,
                presentation,
                source,
                Rectangle::new(iced::Point::ORIGIN, iced::Size::new(640.5, 320.25)),
                640,
                320,
            );
            let records = capture.take_fields();
            if enabled {
                assert_eq!(records.len(), 2);
                assert_eq!(
                    records[0].3,
                    super::ReportFields::MeasuredPair([presentation, source], [640.5, 320.25])
                );
                assert_eq!(
                    records[1].3,
                    super::ReportFields::Integers([presentation, source, 640, 320])
                );
            } else {
                assert!(records.is_empty());
            }

            // Logical state and physical metadata settle independently. A newer
            // control snapshot cannot relabel the retained physical product.
            drop(driver.advance(
                &model,
                &settings,
                1.5,
                &router,
                FeatureId::Explore,
                Some(surface),
                false,
            ));
            assert!(capture.records().is_empty());
            model.explore.snapshot.as_mut().unwrap().revision = 10;
            drop(driver.advance(
                &model,
                &settings,
                1.5,
                &router,
                FeatureId::Explore,
                Some(surface),
                false,
            ));
            assert!(capture.records().is_empty());
            let snapshot = model.explore.snapshot.as_mut().unwrap();
            snapshot.revision = 12;
            snapshot.mode = ExploreMode::Detail;
            drop(driver.advance(
                &model,
                &settings,
                1.5,
                &router,
                FeatureId::Explore,
                Some(surface),
                false,
            ));
            let records = capture.records();
            assert_eq!(records.len(), if enabled { 1 } else { 0 });
            if enabled {
                assert_eq!(records[0].0, "integration.explore_state");
                assert_eq!(records[0].1, explore::DETAIL_WORKSPACE_ID);
            }
            let image = crate::generated::ExploreImageMetadata::fixture(
                model.explore.snapshot.as_ref().unwrap(),
                crate::view_model::test_support::visual_frame(
                    crate::generated::PresentationSourceKind::Explore,
                    2,
                ),
            );
            let next = crate::presentation_surface::FrameReady {
                content_sequence: 2,
                presentation_revision: frame.presentation_revision + 1,
                content_width: image.frame.extent.width,
                content_height: image.frame.extent.height,
                ..frame
            };
            crate::presentation_surface::metadata::install_explore(next, &image);
            drop(driver.advance(
                &model,
                &settings,
                1.5,
                &router,
                FeatureId::Explore,
                Some(crate::view_model::test_support::physical_surface(next)),
                false,
            ));
            let records = capture.records();
            assert_eq!(records.len(), if enabled { 1 } else { 0 });
            if enabled {
                assert_eq!(records[0].0, "integration.explore_frame");
                assert_eq!(records[0].3[0], 2.0);
            }

            let bounds = Rectangle::new(iced::Point::new(12.0, 24.0), iced::Size::new(96.0, 32.0));
            for _ in 0..2 {
                driver.driver.phase = Phase::ExploreOpen;
                driver.widgets.begin_location();
                driver.update(Message::Located {
                    input_area: None,
                    control: EXPLORE_OPEN.into(),
                    bounds,
                });
                // The native fixture has no Firefox click adapter. Its existing
                // failure behavior still follows the real located-style route.
                assert_eq!(driver.driver.phase, Phase::Failed);
                assert!(!driver.widgets.location_pending());
                assert!(COMPLETION_WITHOUT_INPUT.with(Cell::get));
                let records = capture.records();
                if enabled {
                    assert_eq!(
                        records,
                        vec![
                            (
                                "integration.control_bounds".into(),
                                EXPLORE_OPEN.into(),
                                "".into(),
                                [12.0, 24.0, 96.0, 32.0]
                            ),
                            (
                                "integration.failed".into(),
                                "".into(),
                                "Firefox click dispatch failed".into(),
                                [0.0; 4]
                            ),
                        ]
                    );
                } else {
                    assert!(records.is_empty());
                }
            }
            STYLES.with(|styles| {
                let styles = styles.borrow();
                let styles = styles.as_ref().unwrap();
                assert_eq!(styles.len(), usize::from(enabled));
                if enabled {
                    let fluent =
                        crate::fluent_theme::conformance(&crate::fluent_theme::app_theme(false));
                    let color = fluent.primary_color;
                    assert_eq!(
                        styles[0],
                        (
                            EXPLORE_OPEN.into(),
                            "shared-primary".into(),
                            [color.r, color.g, color.b, color.a].map(f64::from),
                            bounds,
                            Vec::new(),
                        )
                    );
                }
            });
            driver.driver.phase = Phase::Complete;
            driver
                .reset_scenario(
                    "source".into(),
                    "compiled".into(),
                    "512".into(),
                    "quiet".into(),
                )
                .unwrap();
            assert_eq!(driver.driver.phase, Phase::AwaitBootstrap);
            assert_eq!(driver.driver.reporting.state_is_absent(), !enabled);
            driver.driver.reporting.observe(|state| {
                assert_eq!(state.reported_phase, None);
                assert_eq!(state.explore_snapshot_revision, 0);
                assert_eq!(state.explore_image_identity, None);
                assert_eq!(state.reopen_wait_revision, 0);
                assert!(state.rendered.empty());
                assert!(!state.scroll_placeholder_reported);
            });
            drop(driver.advance(
                &model,
                &settings,
                1.0,
                &router,
                FeatureId::Explore,
                Some(surface),
                false,
            ));
            assert_eq!(driver.driver.phase, Phase::TrainNavigation);
            if !enabled {
                assert!(capture.records().is_empty());
            }
            for dark in [false, true] {
                driver.driver.phase = Phase::Complete;
                driver
                    .reset_scenario(
                        "source".into(),
                        "compiled".into(),
                        "512".into(),
                        "terminal".into(),
                    )
                    .unwrap();
                let mut settings = crate::view::settings::SettingsModel::default();
                settings.install(model.settings_snapshot.as_ref().unwrap());
                settings.draft.as_mut().unwrap().ui.darkmode = dark;
                drop(driver.advance(
                    &model,
                    &settings,
                    1.0,
                    &router,
                    FeatureId::Explore,
                    Some(surface),
                    false,
                ));
                assert_eq!(driver.driver.phase, Phase::TrainNavigation);
                STYLES.with(|styles| styles.borrow_mut().as_mut().unwrap().clear());
                driver.driver.reporting.observe(|state| {
                    state.style(EXPLORE_OPEN, bounds, None, 1.0);
                    state.style(EXPLORE_OPEN, bounds, None, 1.0);
                    state.style(BENCHMARK_OVERRIDE, bounds, None, 1.0);
                    state.style(BENCHMARK_OVERRIDE, bounds, None, 1.0);
                });
                STYLES.with(|styles| assert!(styles.borrow().as_ref().unwrap().is_empty()));
                draw_controls(&driver.driver.reporting, &mut renderer, dark, None);
                draw_controls(&driver.driver.reporting, &mut renderer, dark, None);
                STYLES.with(|styles| {
                    let styles = styles.borrow();
                    let styles = styles.as_ref().unwrap();
                    assert_eq!(styles.len(), if enabled { 2 } else { 0 });
                    if enabled {
                        let theme = crate::fluent_theme::app_theme(dark);
                        let primary = crate::fluent_theme::conformance(&theme).primary_color;
                        assert_eq!(
                            styles[0].2,
                            [primary.r, primary.g, primary.b, primary.a].map(f64::from)
                        );
                        let (id, _, ink, _, references) = &styles[1];
                        assert_eq!(id, BENCHMARK_OVERRIDE);
                        let [declared, ordinary, outline, surface] = references.as_slice() else {
                            panic!("missing checkbox style observations")
                        };
                        assert_eq!(ink, declared);
                        assert_eq!(ink, outline);
                        assert_ne!(ink, ordinary);
                        assert_eq!(ink[3], 1.0);
                        let color =
                            iced::Color::from_rgb(ink[0] as f32, ink[1] as f32, ink[2] as f32);
                        let background = theme.tokens().neutral_background1;
                        assert_eq!(
                            *surface,
                            [background.r, background.g, background.b, background.a].map(f64::from)
                        );
                        assert!(color.relative_contrast(background) >= 4.5);
                    }
                });
                if !enabled {
                    assert!(capture.records().is_empty());
                    assert!(driver.driver.reporting.state_is_absent());
                }
            }
        }
    }

    #[test]
    fn focused_fill_and_model_heading_come_from_the_actual_widgets() {
        use iced::advanced::widget::Operation;
        use iced::widget::{column, container, text};
        let capture = Capture::new(true);
        let owner = super::Owner::new();
        let mut renderer = crate::test_support::widgets::renderer();
        let fill = iced::Color::from_rgb8(27, 163, 51);
        draw_controls(&owner, &mut renderer, true, Some(fill));
        owner.observe(|state| {
            state.style(
                EXPLORE_OPEN,
                Rectangle::with_size(iced::Size::new(96.0, 32.0)),
                None,
                1.0,
            )
        });
        STYLES.with(|styles| {
            let styles = styles.borrow();
            assert_eq!(
                styles.as_ref().unwrap()[0].2,
                [fill.r, fill.g, fill.b, fill.a].map(f64::from)
            );
        });
        let _ = capture.records();
        let content: crate::fluent_theme::Element<'_, ()> = column![
            text("Outside the card"),
            container(column![
                text("Observed title"),
                container(text("Status:")).id(crate::view::workflow::model_card::TRAIN_STATUS_ID),
            ])
            .id(TRAIN_MODEL_CARD),
            text("Outside the status"),
        ]
        .into();
        let mut ui = iced_runtime::UserInterface::build(
            content,
            iced::Size::new(320.0, 160.0),
            Default::default(),
            &mut renderer,
        );
        let mut copy = super::rendered::model_copy();
        ui.operate(&renderer, &mut copy);
        let _ = copy.finish();
        assert_eq!(
            capture.records(),
            [(
                "integration.model_copy".into(),
                TRAIN_MODEL_CARD.into(),
                "Observed title".into(),
                [0.0; 4]
            )]
        );
    }

    #[test]
    fn passive_reporting_and_failure_receipts_have_independent_activation() {
        for enabled in [false, true] {
            let capture = Capture::new(enabled);
            let arguments = Cell::new(0);
            let evaluate = |index| {
                assert_eq!(arguments.replace(index), index - 1);
            };
            record!(
                {
                    evaluate(1);
                    "integration.observation"
                },
                {
                    evaluate(2);
                    "control"
                },
                {
                    evaluate(3);
                    "detail"
                },
                {
                    evaluate(4);
                    [1.0, 2.0, 3.0, 4.0]
                },
            );
            assert_eq!(arguments.get(), if enabled { 4 } else { 0 });
            let records = capture.records();
            if enabled {
                assert_eq!(
                    records,
                    [(
                        "integration.observation".into(),
                        "control".into(),
                        "detail".into(),
                        [1.0, 2.0, 3.0, 4.0]
                    )]
                );
            } else {
                assert!(records.is_empty());
            }
            let mut driver = Controller::new(
                true,
                false,
                String::new(),
                String::new(),
                String::new(),
                "quiet".into(),
            );
            let (model, frame) = crate::view_model::test_support::explore_presentation();
            let surface = crate::view_model::test_support::physical_surface(frame);
            let snapshot = model.explore.snapshot.as_ref().unwrap();
            let query_count = Cell::new(0);
            let message = crate::view::router::Message::Navigation(FeatureId::Explore);
            driver.observe_workspace_message(|| {
                query_count.set(query_count.get() + 1);
                (&message, FeatureId::Train)
            });
            driver.observe_reporting(|state| {
                query_count.set(query_count.get() + 1);
                state.observe_navigation_outcome(FeatureId::Explore, FeatureId::Train);
                state.observe_authoritative_route(
                    "settings.event",
                    FeatureId::Explore,
                    FeatureId::Explore,
                );
                for candidate in [
                    Some(surface),
                    None,
                    Some(crate::presentation_surface::Surface { high: 9, ..surface }),
                ] {
                    state.observe_native_frame(frame, candidate);
                }
                state.observe_explore_open_request(false, true);
                state.observe_explore_open_layout(false, Some(snapshot), 4);
                state.observe_explore_open_submission(true);
                let request = crate::generated::ExploreFilterUpdate {
                    filter: snapshot.filter.clone(),
                    overlay: snapshot.overlay.clone(),
                };
                state.observe_explore_filter_request(&request, Some(snapshot), true, false);
                state.observe_explore_filter_submission(false);
                state.observe_explore_filter_settlement("intent-reply", None, false);
                state.observe_explore_filter_settlement("system-event", Some(snapshot), true);
                state.scroll_placeholder(snapshot);
                state.scroll_placeholder(snapshot);
                state.reset_scroll();
                state.scroll_placeholder(snapshot);
                state.reopen_wait(Some(frame), snapshot, 0, 0, false, None);
                state.reopen_wait(Some(frame), snapshot, 0, 0, false, None);
                state.located(&Phase::AdvancedField(2), "field", Rectangle::default());
            });
            driver.driver.fail_detail(|| {
                query_count.set(query_count.get() + 1);
                format!("failure {}", 7).into()
            });
            assert_eq!(driver.driver.phase, Phase::Failed);
            driver.driver.report_phase_progress();
            driver.driver.report_phase_progress();
            driver.observe_reporting(|_| panic!("failed controller ran passive reporting"));
            assert_eq!(query_count.get(), if enabled { 3 } else { 1 });
            let records = capture.records();
            if !enabled {
                assert!(records.is_empty());
                assert!(driver.driver.reporting.state_is_absent());
                STYLES.with(|styles| assert!(styles.borrow().as_ref().unwrap().is_empty()));
                continue;
            }
            assert_eq!(
                records
                    .iter()
                    .map(|record| record.0.as_str())
                    .collect::<Vec<_>>(),
                [
                    "integration.navigation_message",
                    "integration.navigation_outcome",
                    "integration.route_state",
                    "integration.native_frame",
                    "integration.native_frame",
                    "integration.native_frame",
                    "integration.explore_open_request",
                    "integration.explore_open_layout",
                    "integration.explore_open_submission",
                    "integration.explore_filter_request",
                    "integration.explore_filter_submission",
                    "integration.explore_filter_settlement",
                    "integration.explore_filter_settlement",
                    "integration.explore_scroll_placeholder",
                    "integration.explore_scroll_placeholder",
                    "integration.explore_reopen_wait",
                    "integration.control_bounds",
                    "integration.advanced_field",
                    "integration.failed",
                    "integration.phase_progress",
                ]
            );
            assert_eq!(
                records[0].1,
                crate::view::navigation::stable_id(FeatureId::Explore)
            );
            assert_eq!(
                records[0].2,
                crate::view::navigation::label(FeatureId::Train)
            );
            assert_eq!(records[2].3, [1.0, 0.0, 0.0, 0.0]);
            for (index, detail, matching) in [
                (3, "accepted", 1.0),
                (4, "surface-missing", 0.0),
                (5, "rejected", 0.0),
            ] {
                assert_eq!(records[index].2, detail);
                assert_eq!(
                    records[index].3,
                    [
                        frame.content_sequence as f64,
                        frame.presentation_revision as f64,
                        0.0,
                        matching
                    ]
                );
            }
            assert_eq!(records[6].3, [0.0, 1.0, 0.0, 0.0]);
            assert_eq!(records[7].2, "waiting-for-measurement");
            assert_eq!(
                records[7].3,
                [
                    snapshot.dataset.identity as f64,
                    snapshot.revision as f64,
                    4.0,
                    snapshot.order.matchingcount as f64
                ]
            );
            assert_eq!(records[8].2, "submitted");
            assert_eq!(records[9].2, "rejected-local-edits");
            assert_eq!(records[10].2, "rejected");
            assert_eq!(records[11].2, "snapshot-unavailable");
            assert_eq!(
                records[12].2,
                if snapshot.filter.order == ExploreOrder::Shuffled {
                    "shuffled"
                } else {
                    "sequential"
                }
            );
            assert_eq!(records[17].2, "fixed-2");
            assert_eq!(records[18].2, "failure 7");
            assert_eq!(records[19].2, "Failed");
        }
    }

    #[test]
    fn quiet_reporting_preserves_pressure_and_typed_settlement_receipts() {
        let capture = Capture::new(false);
        let mut driver = Controller::new(
            true,
            false,
            String::new(),
            String::new(),
            String::new(),
            "quiet".into(),
        );
        let (mut connection, _transport_capture) =
            crate::transport_connection::Connection::test_channel();
        connection.observe_integration_pressure(1);
        let expected = |kind, progress, failureline, failure: &str| {
            crate::generated::IntegrationControl {
                protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
                receipt: crate::generated::IntegrationControlReceipt {
                    kind,
                    sequence: 1,
                    progress,
                    failureline,
                    failure: failure.into(),
                    readgeneration: 0,
                    compiledindex: 0,
                },
            }
            .encode()
            .unwrap()
        };
        let mut wire = Vec::new();
        driver.publish_control(&mut connection);
        connection.capture_output(&mut wire).unwrap();
        assert_eq!(
            wire,
            vec![expected(IntegrationControlKind::Progress, 5, 0, "")]
        );
        wire.clear();
        let sample_count = 129;
        for index in 0..sample_count {
            let mut mouse = crate::workspace_input::record(
                crate::generated::WorkspaceMouseKind::Motion,
                Some(crate::generated::WorkspacePoint {
                    x: index as f32,
                    y: 1.0,
                }),
            );
            mouse.source = crate::generated::PresentationSourceKind::Annotation;
            mouse.documentepoch = 1;
            connection.send_workspace_mouse(mouse).unwrap();
        }
        connection.capture_output(&mut wire).unwrap();
        assert_eq!(wire.len(), sample_count + 1);
        assert_eq!(
            wire.last().unwrap(),
            &expected(IntegrationControlKind::PressureEntered, 0, 0, "")
        );
        driver.driver.phase = Phase::Complete;
        assert!(connection.integration_pressure_settled());
        wire.clear();
        driver.publish_control(&mut connection);
        connection.capture_output(&mut wire).unwrap();
        assert_eq!(
            wire,
            vec![expected(IntegrationControlKind::Settled, 10, 0, "")]
        );
        let failure_detail = "Protocol: Invalid snapshot: inconsistent frame revision";
        let failure_line = line!() + 1;
        driver.driver.fail(failure_detail);
        assert_eq!(driver.driver.failure_line, failure_line);
        driver.publish_control(&mut connection);
        wire.clear();
        connection.capture_output(&mut wire).unwrap();
        assert_eq!(
            wire,
            vec![expected(
                IntegrationControlKind::Failed,
                15,
                failure_line,
                failure_detail
            )]
        );
        let forwarded_line = line!() + 1;
        driver.driver.fail("static quiet failure");
        assert_eq!(driver.driver.failure_line, forwarded_line);
        assert!(
            driver
                .reset_scenario(String::new(), String::new(), String::new(), "quiet".into())
                .is_err()
        );
        driver.driver.phase = Phase::Complete;
        driver
            .reset_scenario(String::new(), String::new(), String::new(), "quiet".into())
            .unwrap();
        assert_eq!(driver.driver.control_progress, 0);
        assert_eq!(driver.driver.failure_line, 0);
        assert_eq!(driver.driver.control_phase, None);
        assert!(driver.driver.reporting.state_is_absent());
        assert!(capture.records().is_empty());
    }
}
// Captures exist only within these fixtures; ordinary enabled execution
// retains neither records nor instrumentation counters in Rust.
#[cfg(test)]
pub(super) struct Capture;
#[cfg(test)]
impl Capture {
    pub(super) fn new(enabled: bool) -> Self {
        initialize_reporting(enabled, false);
        RECORDS.with(|records| *records.borrow_mut() = Some(Vec::new()));
        STYLES.with(|styles| *styles.borrow_mut() = Some(Vec::new()));
        Self
    }

    fn take_fields(&self) -> Vec<(String, String, String, ReportFields)> {
        RECORDS.with(|records| std::mem::take(records.borrow_mut().as_mut().unwrap()))
    }

    pub(super) fn records(&self) -> Vec<(String, String, String, [f64; 4])> {
        self.take_fields()
            .into_iter()
            .map(|(event, control, detail, fields)| {
                let exact_number = |value: u64| {
                    let number = value as f64;
                    assert_eq!(
                        number as u128,
                        u128::from(value),
                        "assert large IDs with take_fields"
                    );
                    number
                };
                let values = match fields {
                    ReportFields::Measurements(values) => values,
                    ReportFields::Integers(values) => values.map(exact_number),
                    ReportFields::MeasuredPair([a, b], [c, d]) => {
                        [exact_number(a), exact_number(b), c, d]
                    }
                };
                (event, control, detail, values)
            })
            .collect()
    }
}
#[cfg(test)]
impl Drop for Capture {
    fn drop(&mut self) {
        RECORDS.with(|records| *records.borrow_mut() = None);
        STYLES.with(|styles| *styles.borrow_mut() = None);
        initialize_reporting(false, false);
    }
}
