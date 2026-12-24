//! Dataset compilation presentation; native state alone decides settlement.
use crate::studio::compile_progress;
pub(crate) mod fixtures;

use crate::fluent_theme::Element;
use crate::generated::{
    ArtifactTerminalOutcome, ArtifactUiState, BenchmarkDatasetSource, BenchmarkSourceProgress,
    DatasetCompileActivity, DatasetCompilePhase, DatasetCompileTrack, DatasetCompileUnit,
};

pub(crate) const AREA_ID: &str = "train.dataset.progress.area";
pub(crate) const WORK_ID: &str = "train.dataset.progress.work";
pub(crate) const TRACK_IDS: [&str; 3] = [
    "train.dataset.progress.acquisition",
    "train.dataset.progress.labels",
    "train.dataset.progress.pixels",
];

pub(super) fn cancelling(state: Option<&ArtifactUiState>) -> bool {
    state.is_some_and(|state| {
        state.active && state.terminal.outcome == ArtifactTerminalOutcome::CancellationRequested
    })
}

fn heading(state: &ArtifactUiState) -> String {
    if cancelling(Some(state)) {
        return "Cancelling…".into();
    }
    if state.active {
        return match state.progress.phase {
            crate::generated::DatasetCompilePhase::Idle => "Preparing compilation".into(),
            phase => format!("{phase:?}"),
        };
    }
    match state.terminal.outcome {
        ArtifactTerminalOutcome::Idle => "",
        ArtifactTerminalOutcome::Succeeded => "Completed",
        ArtifactTerminalOutcome::Failed => "",
        ArtifactTerminalOutcome::Cancelled => "Cancelled",
        ArtifactTerminalOutcome::Refused => "",
        ArtifactTerminalOutcome::CancellationRequested => "Cancelling…",
    }
    .into()
}

fn show_tracks(state: &ArtifactUiState) -> bool {
    state.active && !cancelling(Some(state))
}

// Integer formatting preserves all u64 digits, independently of bar precision.
fn count(value: u64) -> String {
    let digits = value.to_string();
    let mut grouped = String::with_capacity(digits.len() + digits.len() / 3);
    for (index, digit) in digits.chars().enumerate() {
        if index != 0 && (digits.len() - index).is_multiple_of(3) {
            grouped.push(',');
        }
        grouped.push(digit);
    }
    grouped
}

fn size(bytes: u64) -> String {
    if bytes == 0 {
        return "0 KiB".into();
    }
    let mut divisor = 1024_u64;
    let mut unit = "KiB";
    for candidate in ["MiB", "GiB", "TiB"] {
        if bytes < divisor * 1024 {
            break;
        }
        divisor *= 1024;
        unit = candidate;
    }
    // Sub-KiB values retain three decimal places, so even one byte is nonzero.
    let precision = if bytes < 1024 { 1000_u128 } else { 10 };
    let rounded = (u128::from(bytes) * precision + u128::from(divisor) / 2) / u128::from(divisor);
    let whole = count((rounded / precision) as u64);
    let fraction = rounded % precision;
    if precision == 1000 {
        format!("{whole}.{fraction:03} {unit}")
    } else {
        format!("{whole}.{fraction} {unit}")
    }
}

fn quantity(completed: u64, total: Option<u64>, complete: bool, bytes: bool) -> String {
    let format = if bytes { size } else { count };
    match total {
        Some(total) if complete && completed == total => format(completed),
        Some(total) => format!("{} / {}", format(completed), format(total)),
        None => format!("{} / ?", format(completed)),
    }
}

fn track_caption(track: &DatasetCompileTrack) -> String {
    let activity = if track.activity == DatasetCompileActivity::Unnecessary {
        "No acquisition needed"
    } else if track.complete {
        "Complete"
    } else if !track.active {
        "Waiting"
    } else {
        match track.activity {
            DatasetCompileActivity::Waiting => "Waiting",
            DatasetCompileActivity::Unnecessary => "No acquisition needed",
            DatasetCompileActivity::Acquiring => "Acquiring sources",
            DatasetCompileActivity::Normalizing => "Normalizing annotations",
            DatasetCompileActivity::Preparing => "Preparing labels and masks",
            DatasetCompileActivity::Compiling => "Compiling image pixels",
            DatasetCompileActivity::Complete => "Complete",
        }
    };
    let mut caption = format!(
        "{activity} · {}",
        quantity(
            track.completed,
            track.totalknown.then_some(track.total),
            track.complete,
            track.unit == DatasetCompileUnit::Bytes
        )
    );
    match track.unit {
        DatasetCompileUnit::Rows => caption.push_str(" rows"),
        DatasetCompileUnit::Images => caption.push_str(" images"),
        DatasetCompileUnit::Items | DatasetCompileUnit::Bytes => {}
    }
    if track.invalidated != 0 {
        caption.push_str(&format!(
            " · {} invalidated by repair",
            count(track.invalidated)
        ));
    }
    caption
}

fn track_ratio(track: &DatasetCompileTrack) -> Option<f32> {
    (track.totalknown && track.total != 0 && track.activity != DatasetCompileActivity::Unnecessary)
        .then(|| (track.completed as f64 / track.total as f64) as f32)
}

fn source_heading(source: &BenchmarkSourceProgress) -> String {
    let status = if source.complete {
        if source.cachehit {
            "Cached"
        } else {
            "Complete"
        }
    } else if source.activity.is_empty() {
        "Waiting"
    } else {
        "Active"
    };
    let name = match source.source {
        BenchmarkDatasetSource::KCoco2017 => "COCO 2017",
        BenchmarkDatasetSource::KObjects365V2 => "Objects365 v2",
        BenchmarkDatasetSource::KOpenImagesV7 => "Open Images v7",
        BenchmarkDatasetSource::KCoconut => "COCONut",
        BenchmarkDatasetSource::KObjects365V1 => "Objects365 v1",
    };
    format!("{name} · {status}")
}

fn source_summary(source: &BenchmarkSourceProgress) -> String {
    // Initial rows have neutral zero totals. A nonzero total establishes a
    // quantity; source completion also establishes an actually empty source.
    let bytes_known = source.bytetotalknown && (source.totalbytes != 0 || source.complete);
    let images_known = source.totalimages != 0 || source.complete;
    format!(
        "{} · {} images",
        quantity(
            source.completedbytes,
            bytes_known.then_some(source.totalbytes),
            source.complete,
            true
        ),
        quantity(
            source.completedimages,
            images_known.then_some(source.totalimages),
            source.complete,
            false
        )
    )
}

fn source_details(source: &BenchmarkSourceProgress) -> String {
    let mut details = Vec::with_capacity(4);
    let transfer = source.transfer.as_ref().filter(|_| !source.complete);
    if let Some(transfer) = transfer {
        let mut current = quantity(
            transfer.completedbytes,
            (transfer.totalbytes != 0).then_some(transfer.totalbytes),
            false,
            true,
        );
        if transfer.cachehit {
            current.push_str(" reused");
        }
        if transfer.attempt != 0 && !transfer.cachehit {
            current.push_str(&format!(
                " · attempt {}",
                count(u64::from(transfer.attempt))
            ));
        }
        if transfer.resumed {
            current.push_str(&format!(" · {} retained", size(transfer.retainedbytes)));
        }
        details.push(current);
    }
    if source.retrycount != 0 {
        details.push(format!("{} retries", count(source.retrycount)));
    }
    if source.resumed && !transfer.is_some_and(|transfer| transfer.resumed) {
        details.push("Resumed".into());
    }
    if source.invalidatedimages != 0 {
        details.push(format!(
            "{} images invalidated",
            count(source.invalidatedimages)
        ));
    }
    details.join(" · ")
}

fn work_is_bytes(phase: DatasetCompilePhase) -> bool {
    matches!(
        phase,
        DatasetCompilePhase::Downloading | DatasetCompilePhase::Extracting
    )
}

fn work_caption(state: &ArtifactUiState) -> Option<String> {
    let progress = &state.progress;
    (show_tracks(state) && progress.phase != DatasetCompilePhase::Idle).then(|| {
        format!(
            "{} · {}",
            heading(state),
            quantity(
                progress.completed,
                (progress.total != 0).then_some(progress.total),
                false,
                work_is_bytes(progress.phase)
            )
        )
    })
}

fn metrics(progress: &crate::generated::ArtifactProgress) -> String {
    let rate = if work_is_bytes(progress.phase) {
        size
    } else {
        count
    };
    [
        (progress.elapsedseconds != 0)
            .then(|| format!("{}s elapsed", count(progress.elapsedseconds))),
        (progress.remainingseconds != 0)
            .then(|| format!("{}s remaining", count(progress.remainingseconds))),
        (progress.throughputpersecond != 0)
            .then(|| format!("{}/s", rate(progress.throughputpersecond))),
        (progress.projectedoutputbytes != 0)
            .then(|| format!("{} projected", size(progress.projectedoutputbytes))),
        (progress.droppedinstances != 0)
            .then(|| format!("{} instances dropped", count(progress.droppedinstances))),
        (progress.quarantinedimages != 0)
            .then(|| format!("{} images quarantined", count(progress.quarantinedimages))),
    ]
    .into_iter()
    .flatten()
    .collect::<Vec<_>>()
    .join(" · ")
}

pub(crate) struct CompileProgress<'a> {
    active: Option<&'a ArtifactUiState>,
    pub(crate) heading: String,
    pub(crate) work: String,
    pub(crate) detail: &'a str,
    pub(crate) artifact: &'a str,
}

impl crate::studio::Page for CompileProgress<'_> {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

pub(crate) struct ActiveCompile<'a> {
    pub(crate) generation: u64,
    pub(crate) activity: &'a str,
    pub(crate) metrics: String,
    pub(crate) acquisition: CompileTrack,
    pub(crate) labels: CompileTrack,
    pub(crate) pixels: CompileTrack,
    pub(crate) sources: Sources<'a>,
}

pub(crate) struct CompileTrack {
    pub(crate) caption: String,
    pub(crate) ratio: Option<f32>,
}

impl From<&DatasetCompileTrack> for CompileTrack {
    fn from(track: &DatasetCompileTrack) -> Self {
        Self {
            caption: track_caption(track),
            ratio: track_ratio(track),
        }
    }
}

pub(crate) struct Sources<'a>(&'a [BenchmarkSourceProgress]);

pub(crate) struct Source<'a> {
    pub(crate) fact: &'a BenchmarkSourceProgress,
    pub(crate) heading: String,
    pub(crate) summary: String,
    pub(crate) detail: String,
}

impl Sources<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Source<'_>> {
        self.0.iter().map(|fact| Source {
            fact,
            heading: source_heading(fact),
            summary: source_summary(fact),
            detail: source_details(fact),
        })
    }
}

impl<'a> CompileProgress<'a> {
    fn new(state: Option<&'a ArtifactUiState>) -> Self {
        let work = state.and_then(work_caption);
        let terminal = state.filter(|state| {
            !state.active
                && !matches!(
                    state.terminal.outcome,
                    ArtifactTerminalOutcome::Failed | ArtifactTerminalOutcome::Refused
                )
        });
        Self {
            active: state.filter(|state| show_tracks(state)),
            heading: state
                .filter(|_| work.is_none())
                .map(heading)
                .unwrap_or_default(),
            work: work.unwrap_or_default(),
            detail: terminal.map_or("", |state| &state.terminal.detail),
            artifact: terminal.map_or("", |state| &state.terminal.artifact),
        }
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = ActiveCompile<'a>> {
        self.active.into_iter().map(|state| {
            let progress = &state.progress;
            ActiveCompile {
                generation: state.generation,
                activity: &progress.activity,
                metrics: metrics(progress),
                acquisition: (&progress.tracks.acquisition).into(),
                labels: (&progress.tracks.labels).into(),
                pixels: (&progress.tracks.pixels).into(),
                sources: Sources(&progress.sources),
            }
        })
    }
}

pub(crate) fn view<Message: 'static>(state: Option<&ArtifactUiState>) -> Element<'static, Message> {
    let facts = CompileProgress::new(state);
    let body: Element<'static, Message> =
        compile_progress::view(&compile_progress::State::default(), &facts)
            .map(|never| match never {});
    crate::view::shared::disclosure(AREA_ID, true, body)
        .reserve(
            state
                .filter(|state| state.active)
                .map(|state| state.generation),
        )
        .into()
}

#[cfg(test)]
mod tests;
