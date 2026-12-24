//! Shared inputs for rendered and unit training fixtures, never native admission policy.
use crate::generated::*;

pub(crate) fn metric_source(modelid: u64) -> TrainingMetricSource {
    TrainingMetricSource {
        scope: if modelid == 0 {
            TrainingRecordScope::SynchronizedSession
        } else {
            TrainingRecordScope::Model
        },
        modelid,
        weights: if modelid == 0 {
            EvaluatedWeights::Ordinary
        } else {
            EvaluatedWeights::Ema
        },
    }
}

pub(crate) struct Lane<'a> {
    pub(crate) feature: FeatureId,
    pub(crate) validation: bool,
    pub(crate) lanes: i32,
    pub(crate) batch: u64,
    pub(crate) constraint: SettingsLeafConstraint,
    pub(crate) execution: Option<&'a ExecutionFacts>,
}

pub(crate) struct LaneFixture<'a> {
    pub(crate) aggregate: u64,
    pub(crate) rows: [Lane<'a>; 4],
}

impl crate::studio::Global for LaneFixture<'_> {}

pub(crate) fn unresolved_class_layout() -> ModelClassLayout {
    ModelClassLayout {
        version: 1,
        foreground: OrderedClassCatalog {
            names: Vec::new(),
            keypoints: None,
        },
        classnameevidence: OrderedClassCatalog {
            names: Vec::new(),
            keypoints: None,
        },
        slots: Vec::new(),
        scores: ClassScoreEncoding::SigmoidLogits,
        noobject: NoObjectEncoding::AllNegative,
        provenance: ClassLayoutProvenance {
            origin: ClassLayoutOrigin::Unresolved,
            producer: "fixture".into(),
            artifactsha256: String::new(),
        },
        supervisioninforegroundorder: false,
    }
}
