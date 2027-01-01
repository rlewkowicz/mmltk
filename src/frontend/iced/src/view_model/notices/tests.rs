use super::*;
use crate::generated::*;
use crate::view_model::test_support::{bootstrap_snapshots, bootstrapped};

#[test]
fn desktop_fallback_follows_the_confirmed_route_and_capture_session() {
    let mut model = bootstrapped();
    let mut live = model.live_snapshot.clone().unwrap();
    let install = |model: &mut crate::view_model::ApplicationModel, live: &mut LiveSnapshot| {
        live.revision += 1;
        model
            .install_snapshot(ApplicationSnapshot::Live(live.clone()))
            .unwrap();
    };
    live.running = true;
    live.capture.identity.session = 13;
    live.capture.desktoptransport = Some(DesktopTransport::PipeWire);
    live.capture.desktopstorage = Some(ScreenStorage::DmaBuf);
    live.capture.transportrefusal.clear();
    install(&mut model, &mut live);
    assert!(model.notices.is_empty());
    live.capture.desktopstorage = None;
    live.capture.transportrefusal = "Exporter unavailable".into();
    install(&mut model, &mut live);
    assert!(model.notices.is_empty());
    live.capture.desktopstorage = Some(ScreenStorage::DmaBuf);
    install(&mut model, &mut live);
    let gpu = model.notices.latest().unwrap().clone();
    assert_eq!(gpu.origin, Origin::LiveDesktop);
    assert_eq!(gpu.severity, Severity::Warning);
    assert!(gpu.detail.contains("Exporter unavailable"));
    assert!(gpu.detail.contains("GPU copy"));
    live.capture.identity.generation += 1;
    install(&mut model, &mut live);
    assert_eq!(model.notices.len(), 1);
    assert_eq!(model.notices.latest().unwrap(), &gpu);
    model.notices.dismiss(gpu.id);
    live.capture.transportrefusal = "Updated cause".into();
    install(&mut model, &mut live);
    assert!(model.notices.is_empty());
    let stale = live.clone();
    live.capture.desktopstorage = Some(ScreenStorage::SharedMemory);
    live.capture.transportrefusal = "Modifier refused".into();
    install(&mut model, &mut live);
    model
        .install_snapshot(ApplicationSnapshot::Live(stale))
        .unwrap();
    let cpu = model.notices.latest().unwrap();
    assert!(cpu.detail.contains("CPU upload"));
    assert!(cpu.detail.contains("Modifier refused"));
    assert_eq!(model.notices.len(), 1);
    model.notices.dismiss_all();
    live.capture.desktoptransport = Some(DesktopTransport::DesktopVramDma);
    live.capture.desktopstorage = Some(ScreenStorage::DmaBuf);
    live.capture.transportrefusal.clear();
    install(&mut model, &mut live);
    assert!(model.notices.is_empty());
    live.capture.desktoptransport = Some(DesktopTransport::PipeWire);
    live.capture.transportrefusal = "Presentation changed".into();
    install(&mut model, &mut live);
    assert_eq!(model.notices.len(), 1);
    model.notices.dismiss_all();
    live.running = false;
    install(&mut model, &mut live);
    assert!(model.notices.is_empty());
    live.capture.identity.session += 1;
    live.running = true;
    install(&mut model, &mut live);
    assert_eq!(model.notices.len(), 1);
}

#[test]
fn retention_acknowledges_eviction_and_overflow_without_replaying_conditions() {
    let mut store = NoticeStore::default();
    store.condition(Origin::Transport, true, || failure("offline"));
    let removed = store.latest().unwrap().id;
    for generation in 1..=CAPACITY as u64 {
        store.terminal(Origin::Provider, 0, generation, || {
            Some(failure("same cause, another query"))
        });
    }
    assert_eq!(store.rows.len(), CAPACITY);
    assert!(store.get(removed).is_none());
    assert_eq!(store.overflow.as_ref().unwrap().occurrences, 1);
    store.condition(Origin::Transport, true, || {
        failure("offline, revised detail")
    });
    assert_eq!(store.rows.len(), CAPACITY);
    let summary = store.overflow.as_ref().unwrap().id;
    store.dismiss(summary);
    assert!(store.overflow.is_none());
    store.terminal(Origin::Provider, 0, CAPACITY as u64, || {
        Some(failure("updated cause"))
    });
    assert!(store.overflow.is_none());
    store.terminal(Origin::Provider, 0, CAPACITY as u64 + 1, || {
        Some(failure("next query"))
    });
    assert_eq!(store.overflow.as_ref().unwrap().occurrences, 1);
}
#[test]
fn conditions_retain_order_and_acknowledgement_until_cleared() {
    let mut store = NoticeStore::default();
    for origin in [
        Origin::History,
        Origin::Chart,
        Origin::Gpu(FeatureId::Train),
        Origin::Settings,
        Origin::Clipboard,
    ] {
        store.condition(origin, true, || warning("Warning", "first\nsecond\nlast"));
        let original = store.latest().unwrap().clone();
        store.condition(origin, true, || warning("Warning", "changed"));
        assert_eq!(store.latest().unwrap().id, original.id);
        assert_eq!(
            store.latest().unwrap().content_version,
            original.content_version + 1
        );
        store.dismiss(original.id);
        store.condition(origin, true, || warning("Warning", "changed again"));
        assert!(store.is_empty());
        store.clear_condition(origin);
        store.condition(origin, true, || warning("Warning", "recurred"));
        assert_ne!(store.latest().unwrap().id, original.id);
        store.dismiss_all();
    }
}

#[test]
fn retained_conditions_rebase_only_the_replaced_dataset_or_run() {
    let mut store = NoticeStore::default();
    store.owned_condition(Origin::Explore, 4, true, || failure("retained preview"));
    store.run_condition(Origin::History, "run-a", true, || {
        warning("History", "dropped")
    });
    store.dismiss_all();
    store.owned_condition(Origin::Explore, 4, true, || failure("retained preview"));
    store.run_condition(Origin::History, "run-a", true, || {
        warning("History", "dropped")
    });
    assert!(store.is_empty());
    store.owned_condition(Origin::Explore, 5, true, || failure("retained preview"));
    assert_eq!(store.len(), 1);
    store.run_condition(Origin::History, "run-b", true, || {
        warning("History", "dropped")
    });
    assert_eq!(store.len(), 2);
    store.dismiss_all();
    store.begin_bootstrap();
    store.run_condition(Origin::History, "run-c", true, || {
        warning("History", "older terminal")
    });
    store.end_bootstrap();
    assert!(store.is_empty());
}
#[test]
fn local_payload_bound_and_identity_exhaustion_are_explicit() {
    let mut store = NoticeStore::default();
    store.local(Origin::Clipboard, failure("x".repeat(LOCAL_TEXT_LIMIT + 1)));
    assert_eq!(store.latest().unwrap().origin, Origin::Protocol);
    assert!(store.latest().unwrap().detail.contains("64 KiB"));
    store.next_id = u64::MAX;
    let count = store.len();
    store.terminal(Origin::Provider, 0, 1, || {
        panic!("exhausted notification ID")
    });
    assert_eq!(store.len(), count);
    assert_eq!(store.next_id, u64::MAX);
}
#[test]
fn clipboard_copies_exact_text_and_ignores_every_retired_completion() {
    let mut store = NoticeStore::default();
    store.condition(Origin::History, true, || {
        warning("Long error", "first\n\nlast")
    });
    let id = store.latest().unwrap().id;
    let old = store.begin_copy(id).unwrap();
    assert_eq!(
        store.get(id).unwrap().copy_text(),
        "Long error\n\nfirst\n\nlast"
    );
    let new = store.begin_copy(id).unwrap();
    assert!(!store.finish_copy(old, false));
    assert_eq!(store.get(id).unwrap().copy_state, CopyState::Pending);
    assert_eq!(store.len(), 1);
    store.condition(Origin::History, true, || warning("Long error", "updated"));
    assert!(!store.finish_copy(new, false));
    assert_eq!(store.get(id).unwrap().copy_state, CopyState::Idle);
    assert_eq!(store.len(), 1);
    let current = store.begin_copy(id).unwrap();
    assert!(store.finish_copy(current.clone(), false));
    assert_eq!(store.get(id).unwrap().copy_state, CopyState::Failed);
    assert_eq!(store.len(), 2);
    let failure_id = store.latest().unwrap().id;
    let recursive = store.begin_copy(failure_id).unwrap();
    store.finish_copy(recursive, false);
    assert_eq!(store.len(), 2);
    let retry = store.begin_copy(id).unwrap();
    assert!(store.finish_copy(retry.clone(), true));
    assert!(!store.finish_copy(retry, false));
    assert_eq!(store.get(id).unwrap().copy_state, CopyState::Copied);
    store.dismiss(id);
    store.finish_copy(current, false);
    assert_eq!(store.len(), 1);
}

#[test]
fn copy_completion_follows_the_retained_content_across_cloned_models() {
    let mut original = NoticeStore::default();
    original.condition(Origin::History, true, || failure("start"));
    let id = original.latest().unwrap().id;
    let presentation = original.presentation().clone();
    let mut other = original.clone();
    let pending = original.begin_copy(id).unwrap();
    let independent = other.begin_copy(id).unwrap();
    assert_eq!(pending.attempt, independent.attempt);
    assert_eq!(pending.content_version, independent.content_version);
    assert_eq!(pending.presentation, independent.presentation);
    assert_ne!(pending, independent);
    assert!(!other.finish_copy(pending.clone(), false));
    assert_eq!(other.len(), 1);
    assert_eq!(other.get(id).unwrap().copy_state, CopyState::Pending);
    assert!(other.finish_copy(independent, true));
    assert_eq!(other.presentation(), &presentation);

    let mut inherited = original.clone();
    assert!(inherited.finish_copy(pending.clone(), true));
    assert_eq!(inherited.get(id).unwrap().copy_state, CopyState::Copied);
    assert_eq!(inherited.presentation(), &presentation);
    assert_eq!(original.get(id).unwrap().copy_state, CopyState::Pending);
    assert!(original.finish_copy(pending, true));

    original.condition(Origin::History, true, || failure("one"));
    other.condition(Origin::History, true, || failure("two"));
    let token = original.begin_copy(id).unwrap();
    let other_token = other.begin_copy(id).unwrap();
    assert_eq!(token.attempt, other_token.attempt);
    assert_eq!(token.content_version, other_token.content_version);
    assert!(!other.finish_copy(token, false));
    assert_eq!(other.len(), 1);
    assert!(other.finish_copy(other_token, true));
}

#[test]
fn full_history_preserves_the_copied_content_through_failure_and_retry() {
    let mut store = NoticeStore::default();
    let publish = |store: &mut NoticeStore, generation| {
        store.terminal(Origin::Provider, 0, generation, || {
            Some(failure(format!("Query {generation} failed")))
        });
    };
    let fail_and_retry = |store: &mut NoticeStore, id| {
        let original = store.get(id).unwrap().clone();
        for success in [false, true] {
            let token = store.begin_copy(id).unwrap();
            assert!(store.finish_copy(token, success));
            let retained = store.get(id).unwrap();
            assert_eq!(retained.content_version, original.content_version);
            assert_eq!(retained.presentation(), original.presentation());
            assert_eq!(retained.copy_text(), original.copy_text());
            assert_eq!(retained.occurrences, original.occurrences);
            assert_eq!(
                retained.copy_state,
                if success {
                    CopyState::Copied
                } else {
                    CopyState::Failed
                }
            );
        }
    };
    for generation in 1..=CAPACITY as u64 {
        publish(&mut store, generation);
    }
    let oldest = store.rows.front().unwrap().id;
    fail_and_retry(&mut store, oldest);
    assert!(store.overflow.is_none());

    publish(&mut store, CAPACITY as u64 + 1);
    assert!(store.get(oldest).is_none());
    let overflow = store.overflow.as_ref().unwrap().id;
    fail_and_retry(&mut store, overflow);
    assert_eq!(store.get(overflow).unwrap().occurrences, 1);

    // Other rows can publish the ordinary clipboard condition through FIFO admission.
    let next_oldest = store.rows.front().unwrap().id;
    let current = store.latest().unwrap().id;
    let attempt = store.begin_copy(current).unwrap();
    assert!(store.finish_copy(attempt, false));
    assert_eq!(store.get(current).unwrap().copy_state, CopyState::Failed);
    assert!(store.get(next_oldest).is_none());
    assert_eq!(store.get(overflow).unwrap().occurrences, 2);
    let clipboard = store.latest().unwrap();
    assert_eq!(clipboard.origin, Origin::Clipboard);
    let clipboard = clipboard.id;
    fail_and_retry(&mut store, clipboard);
    assert_eq!(store.get(overflow).unwrap().occurrences, 2);
}

#[test]
fn eviction_retires_an_outstanding_clipboard_attempt() {
    let mut store = NoticeStore::default();
    store.condition(Origin::Clipboard, true, || {
        failure("initial clipboard failure")
    });
    let id = store.latest().unwrap().id;
    let copy = store.begin_copy(id).unwrap();
    for generation in 1..=CAPACITY as u64 {
        store.terminal(Origin::Provider, 0, generation, || {
            Some(failure("provider failure"))
        });
    }
    assert!(store.get(id).is_none());
    assert!(!store.finish_copy(copy, false));
    assert!(
        !store
            .rows()
            .any(|notice| notice.origin == Origin::Clipboard)
    );
    assert_eq!(store.len(), CAPACITY + 1);
}
#[test]
fn every_fixed_source_keeps_terminal_identity_independent_of_text_and_route() {
    let mut store = NoticeStore::default();
    let sources = [
        Origin::Compute(FeatureId::Train),
        Origin::Compute(FeatureId::Validate),
        Origin::Compute(FeatureId::Predict),
        Origin::Compute(FeatureId::Export),
        Origin::Compute(FeatureId::Live),
        Origin::Dataset,
        Origin::Model(FeatureId::Train),
        Origin::Provider,
        Origin::Remote,
        Origin::Checkpoint,
        Origin::Dialog,
        Origin::AnnotationSave,
        Origin::Annotation,
        Origin::Explore,
        Origin::Presentation,
        Origin::Upscale,
        Origin::PredictionInspection,
        Origin::PredictionPreview,
    ];
    for origin in sources {
        store.terminal(origin, 0, 1, || Some(failure("same text")));
        let id = store.latest().unwrap().id;
        store.dismiss(id);
        store.terminal(origin, 0, 1, || Some(failure("new detail after dismissal")));
        assert!(store.is_empty());
        store.terminal(origin, 0, 2, || Some(failure("same text")));
        assert_ne!(store.latest().unwrap().id, id);
        store.dismiss_all();
    }
    assert_eq!(store.frontiers.len(), sources.len() + 1);
}
#[test]
fn simultaneous_training_causes_and_nested_checkpoint_are_observed_independently() {
    let mut model = bootstrapped();
    let mut snapshot = model.workflow.training.clone().unwrap();
    snapshot.revision += 1;
    snapshot.local.generationfrontier += 1;
    snapshot.local.terminal.generation = snapshot.local.generationfrontier;
    snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
    snapshot.local.terminal.detail = "local".into();
    snapshot.offers.revision += 1;
    snapshot.offers.outcome = ProviderQueryOutcome::Failed;
    snapshot.offers.detail = "provider".into();
    snapshot.remote.revision += 1;
    snapshot.remote.outcome = RemoteOperationOutcome::Inconclusive;
    snapshot.remote.detail = "remote".into();
    model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
        snapshot: snapshot.clone(),
    }));
    assert_eq!(model.notices.len(), 3);
    snapshot.inspection.generation += 1;
    snapshot.inspection.status = TrainingInspectionStatus::Failed;
    snapshot.inspection.error = "checkpoint".into();
    model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
        snapshot: snapshot.clone(),
    }));
    assert_eq!(model.notices.len(), 4);
    model.notices.dismiss_all();
    model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
        snapshot,
    }));
    assert!(model.notices.is_empty());
}
#[test]
fn equal_dialog_snapshot_can_carry_its_first_event_only_failure() {
    let mut model = bootstrapped();
    let mut snapshot = model.file_dialog.clone().unwrap();
    snapshot.generation += 1;
    snapshot.active = false;
    model.file_dialog = Some(snapshot.clone());
    model.reduce_event(ApplicationEvent::FileDialogFileDialogFailed(
        FileDialogFailed {
            snapshot: snapshot.clone(),
            detail: "dialog failed\ncomplete detail".into(),
        },
    ));
    assert_eq!(model.notices.len(), 1);
    model.notices.dismiss_all();
    model.reduce_event(ApplicationEvent::FileDialogFileDialogFailed(
        FileDialogFailed {
            snapshot,
            detail: "dialog failed\ncomplete detail".into(),
        },
    ));
    assert!(model.notices.is_empty());
}
#[test]
fn bootstrap_is_atomic_seeds_history_and_preserves_reconnect_frontiers() {
    let mut model = bootstrapped();
    model.report_error(
        crate::view_model::notices::Origin::Transport,
        UiError::transport("offline"),
    );
    let before = model.settings_snapshot.clone();
    assert!(model.install_bootstrap([0, 0], Vec::new()).is_err());
    assert_eq!(model.settings_snapshot, before);
    let mut snapshots: Vec<_> = bootstrap_snapshots();
    for snapshot in &mut snapshots {
        if let ApplicationSnapshot::Training(state) = snapshot {
            state.revision += 1;
            state.local.generationfrontier = 3;
            state.local.terminal.generation = 3;
            state.local.terminal.outcome = ComputeOperationOutcome::Failed;
            state.local.terminal.detail = "completed offline".into();
        }
    }
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, snapshots.clone())
        .unwrap();
    assert!(
        model
            .notices
            .rows()
            .any(|row| row.detail == "completed offline")
    );
    model.notices.dismiss_all();
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, snapshots.clone())
        .unwrap();
    assert!(model.notices.is_empty());
    let mut first = super::super::ApplicationModel::default();
    first
        .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
        .unwrap();
    assert!(first.notices.is_empty());
}
#[test]
fn bootstrap_lower_source_generation_rebases_without_restoring_retained_terminals() {
    let mut store = NoticeStore::default();
    store.terminal(Origin::Provider, 0, 8, || Some(failure("old")));
    store.dismiss_all();
    store.initialized = true;
    store.begin_bootstrap();
    store.terminal(Origin::Provider, 0, 2, || {
        Some(failure("old process history"))
    });
    store.end_bootstrap();
    assert!(store.is_empty());
    store.terminal(Origin::Provider, 0, 3, || Some(failure("new operation")));
    assert_eq!(store.len(), 1);
}
#[test]
fn reply_ring_detects_changed_recent_results_and_ignores_retired_ids() {
    let mut model = bootstrapped();
    let correlation = model
        .begin_intent(ApplicationIntentEndpoint::TrainingStop)
        .unwrap();
    let reply = crate::protocol::IntentReply {
        correlation,
        result: Err(ApplicationErrorRecord {
            category: ApplicationErrorCategory::Failed,
            detail: "stopped".into(),
        }),
    };
    let accepted = model.accept_reply(&reply).unwrap();
    assert_eq!(accepted.endpoint, ApplicationIntentEndpoint::TrainingStop);
    assert_eq!(accepted.correlation, correlation);
    assert!(model.accept_reply(&reply).is_none());
    assert_eq!(model.pending_count(), 1);
    model.abandon_intent(correlation);
    assert!(model.accept_reply(&reply).is_none());
    let mut changed = reply.clone();
    changed.result = Ok(crate::application_codec::Value::Null);
    assert!(model.accept_reply(&changed).is_none());
    assert_eq!(model.notices.latest().unwrap().origin, Origin::Protocol);
    for _ in 0..65 {
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::TrainingStop)
            .unwrap();
        let reply = crate::protocol::IntentReply {
            correlation,
            ..reply.clone()
        };
        assert!(model.accept_reply(&reply).is_some());
        model.abandon_intent(correlation);
    }
    assert_eq!(model.settled_replies.len(), 64);
    model.notices.dismiss_all();
    model.notices.clear_condition(Origin::Protocol);
    assert!(model.accept_reply(&changed).is_none());
    assert!(model.notices.is_empty());
    assert!(model.accept_reply(&reply).is_none());
    for invalid in [0, model.next_correlation, u64::MAX] {
        model.notices.clear_condition(Origin::Protocol);
        assert!(
            model
                .accept_reply(&crate::protocol::IntentReply {
                    correlation: invalid,
                    ..reply.clone()
                })
                .is_none()
        );
        assert_eq!(model.notices.latest().unwrap().origin, Origin::Protocol);
        assert_eq!(
            model.notices.latest().unwrap().detail,
            "IntentReply correlation was never issued"
        );
        model.notices.dismiss_all();
    }
}

#[test]
fn recent_replay_identity_includes_value_shape_order_and_exact_numeric_bits() {
    use crate::application_codec::Value;
    let pairs = [
        (Value::Float(0.0), Value::Float(-0.0)),
        (Value::Unsigned(1), Value::Signed(1)),
        (Value::Array(vec![Value::Bool(true)]), Value::Bytes(vec![1])),
        (Value::Bytes(vec![2, 1]), Value::Bytes(vec![1, 2])),
        (
            Value::Array(vec![Value::Bool(true), Value::Null]),
            Value::Array(vec![Value::Null, Value::Bool(true)]),
        ),
        (
            Value::Object(vec![
                ("first".into(), Value::Null),
                ("second".into(), Value::Null),
            ]),
            Value::Object(vec![
                ("second".into(), Value::Null),
                ("first".into(), Value::Null),
            ]),
        ),
    ];
    let mut model = bootstrapped();
    for (first, changed) in pairs {
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::TrainingStop)
            .unwrap();
        let reply = crate::protocol::IntentReply {
            correlation,
            result: Ok(first),
        };
        assert!(model.accept_reply(&reply).is_some());
        model.abandon_intent(correlation);
        assert!(model.accept_reply(&reply).is_none());
        assert!(model.notices.is_empty());
        let replay = crate::protocol::IntentReply {
            correlation,
            result: Ok(changed),
        };
        for _ in 0..2 {
            assert!(model.accept_reply(&replay).is_none());
        }
        assert_eq!(model.notices.len(), 1);
        assert_eq!(model.notices.latest().unwrap().origin, Origin::Protocol);
        model.notices.dismiss_all();
        model.notices.clear_condition(Origin::Protocol);
    }
}

#[test]
fn unchanged_uncertain_annotation_saves_are_distinct_actual_attempts() {
    let mut model = bootstrapped();
    let mut snapshot = model.annotation.snapshot.clone().unwrap();
    for generation in 1..=2 {
        snapshot.revision += 1;
        snapshot.uirevision = snapshot.revision;
        snapshot.ui.savegeneration = generation;
        snapshot.ui.savestatus = AnnotationSaveStatus::Uncertain;
        model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
            AnnotationChanged {
                snapshot: snapshot.clone(),
            },
        ));
        assert_eq!(model.notices.len(), generation as usize);
    }
    model.notices.dismiss_all();
    // An admitted, canceled or preempted command retains the actual Save result.
    for busy in [true, false] {
        snapshot.revision += 1;
        snapshot.uirevision = snapshot.revision;
        snapshot.busy = busy;
        model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
            AnnotationChanged {
                snapshot: snapshot.clone(),
            },
        ));
        assert!(model.notices.is_empty());
    }
    snapshot.revision += 1;
    snapshot.uirevision = snapshot.revision;
    snapshot.ui.savegeneration = 3;
    snapshot.ui.savestatus = AnnotationSaveStatus::Failed;
    model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
        AnnotationChanged {
            snapshot: snapshot.clone(),
        },
    ));
    let id = model.notices.latest().unwrap().id;
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot: snapshot.clone(),
            detail: "filesystem error\nfull detail".into(),
        },
    ));
    assert_eq!(model.notices.latest().unwrap().id, id);
    assert_eq!(
        model.notices.latest().unwrap().detail,
        "filesystem error\nfull detail"
    );
    model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
        AnnotationChanged { snapshot },
    ));
    assert_eq!(
        model.notices.latest().unwrap().detail,
        "filesystem error\nfull detail"
    );
}

#[test]
fn interaction_endpoint_episode_rearms_without_an_invented_native_identity() {
    let mut notices = NoticeStore::default();
    let origin = Origin::Interaction(interaction_endpoint(0).unwrap());
    notices.condition(origin, true, || failure("rejected"));
    let id = notices.latest().unwrap().id;
    notices.dismiss(id);
    notices.condition(origin, true, || failure("another delivery"));
    assert!(notices.is_empty());
    notices.clear_condition(origin);
    notices.condition(origin, true, || failure("next submission rejected"));
    assert_ne!(notices.latest().unwrap().id, id);
}

#[test]
fn predict_preview_failure_preserves_compute_and_acknowledgement_until_a_new_frame() {
    let mut model = bootstrapped();
    let mut snapshot = model.predict_snapshot.clone().unwrap();
    snapshot.revision += 1;
    snapshot.operation.active = true;
    snapshot.operation.generationfrontier += 1;
    snapshot.operation.terminal.outcome = ComputeOperationOutcome::Idle;
    model.reduce_event(ApplicationEvent::PredictPredictFailed(PredictFailed {
        snapshot: snapshot.clone(),
        detail: "retained preview failed".into(),
    }));
    let notice = model.notices.latest().unwrap();
    assert_eq!(notice.origin, Origin::PredictionPreview);
    assert_eq!(notice.severity, Severity::Warning);
    model.notices.dismiss_all();
    snapshot.revision += 1;
    model.reduce_event(ApplicationEvent::PredictPredictFailed(PredictFailed {
        snapshot: snapshot.clone(),
        detail: "updated preview detail".into(),
    }));
    assert!(model.notices.is_empty());
    snapshot.revision += 1;
    snapshot.previewstatusrevision += 1;
    model.reduce_event(ApplicationEvent::PredictPredictChanged(PredictChanged {
        snapshot: snapshot.clone(),
    }));
    snapshot.revision += 1;
    model.reduce_event(ApplicationEvent::PredictPredictFailed(PredictFailed {
        snapshot,
        detail: "another preview episode".into(),
    }));
    assert_eq!(model.notices.len(), 1);
}

#[test]
fn a_later_annotation_failure_is_not_suppressed_by_a_retained_save_failure() {
    let mut model = bootstrapped();
    let mut snapshot = model.annotation.snapshot.clone().unwrap();
    snapshot.revision += 1;
    snapshot.uirevision = snapshot.revision;
    snapshot.ui.savegeneration = 1;
    snapshot.ui.savestatus = AnnotationSaveStatus::Failed;
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot: snapshot.clone(),
            detail: "save failed".into(),
        },
    ));
    assert_eq!(model.notices.len(), 1);
    assert_eq!(
        model.notices.latest().unwrap().origin,
        Origin::AnnotationSave
    );
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot: snapshot.clone(),
            detail: "save failed".into(),
        },
    ));
    assert_eq!(model.notices.len(), 1);
    model.notices.dismiss_all();
    snapshot.revision += 1;
    snapshot.uirevision = snapshot.revision;
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot,
            detail: "another command failed".into(),
        },
    ));
    assert_eq!(model.notices.len(), 1);
    assert_eq!(model.notices.latest().unwrap().origin, Origin::Annotation);
}

#[test]
fn accepted_request_occurrences_preserve_both_annotation_completion_orders() {
    for reverse in [false, true] {
        let mut model = bootstrapped();
        let endpoint = ApplicationIntentEndpoint::AnnotationEdit;
        let first = model.begin_intent(endpoint).unwrap();
        let second = model.begin_intent(endpoint).unwrap();
        let order = if reverse {
            [second, first]
        } else {
            [first, second]
        };
        for correlation in order {
            let result = ApplicationErrorRecord {
                category: ApplicationErrorCategory::Failed,
                detail: "same rejected edit".into(),
            };
            let reply = crate::protocol::IntentReply {
                correlation,
                result: Err(result.clone()),
            };
            let accepted = model.accept_reply(&reply).unwrap();
            assert_eq!(accepted.endpoint, endpoint);
            assert_eq!(accepted.correlation, correlation);
            model.settle_reply(
                accepted,
                Err(crate::protocol::ApplicationError {
                    category: result.category,
                    detail: result.detail,
                }),
            );
            assert_eq!(
                model.notices.latest().unwrap().origin,
                Origin::Request(endpoint, correlation)
            );
        }
        assert_eq!(model.notices.len(), 2);
        model.notices.dismiss_all();
        for correlation in order {
            let reply = crate::protocol::IntentReply {
                correlation,
                result: Err(ApplicationErrorRecord {
                    category: ApplicationErrorCategory::Failed,
                    detail: "same rejected edit".into(),
                }),
            };
            assert!(model.accept_reply(&reply).is_none());
        }
        assert!(model.notices.is_empty());
        assert!(
            !model
                .notices
                .frontiers
                .iter()
                .any(|slot| matches!(slot.origin, Origin::Request(..)))
        );
    }
}

#[test]
fn disconnect_retires_pending_requests_and_keeps_recent_fingerprints() {
    let mut model = bootstrapped();
    let retired = model
        .begin_intent(ApplicationIntentEndpoint::AnnotationEdit)
        .unwrap();
    let settled = model
        .begin_intent(ApplicationIntentEndpoint::AnnotationSave)
        .unwrap();
    let reply = crate::protocol::IntentReply {
        correlation: settled,
        result: Err(ApplicationErrorRecord {
            category: ApplicationErrorCategory::Failed,
            detail: "save refused".into(),
        }),
    };
    let accepted = model.accept_reply(&reply).unwrap();
    model.settle_reply(
        accepted,
        Err(crate::protocol::ApplicationError {
            category: ApplicationErrorCategory::Failed,
            detail: "save refused".into(),
        }),
    );
    model.peer_disconnected(UiError::transport("offline"));
    model.notices.dismiss_all();
    assert!(model.accept_reply(&reply).is_none());
    assert!(
        model
            .accept_reply(&crate::protocol::IntentReply {
                correlation: retired,
                ..reply.clone()
            })
            .is_none()
    );
    assert!(model.notices.is_empty());
    let defaults = bootstrap_snapshots();
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, defaults)
        .unwrap();
    assert!(model.accept_reply(&reply).is_none());
    assert!(
        model
            .accept_reply(&crate::protocol::IntentReply {
                correlation: retired,
                ..reply.clone()
            })
            .is_none()
    );
    assert!(model.notices.is_empty());
    let current = model
        .begin_intent(ApplicationIntentEndpoint::AnnotationSave)
        .unwrap();
    assert!(current > settled);
    let mut changed = reply;
    changed.result.as_mut().unwrap_err().detail.push('!');
    assert!(model.accept_reply(&changed).is_none());
    assert_eq!(model.notices.latest().unwrap().origin, Origin::Protocol);
    assert_eq!(
        model.pending_intent(current),
        Some(ApplicationIntentEndpoint::AnnotationSave)
    );
}

#[test]
fn bootstrap_failed_save_seeds_its_terminal_ui_revision() {
    let mut model = super::super::ApplicationModel::default();
    let mut snapshots: Vec<_> = bootstrap_snapshots();
    let failed = snapshots
        .iter_mut()
        .find_map(|snapshot| match snapshot {
            ApplicationSnapshot::Annotation(state) => Some(state),
            _ => None,
        })
        .unwrap();
    failed.revision = 20;
    failed.uirevision = 18;
    failed.inputdocumentepoch = 4;
    failed.ui.savegeneration = 7;
    failed.ui.savestatus = AnnotationSaveStatus::Failed;
    let failed = failed.clone();
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
        .unwrap();
    assert!(model.notices.is_empty());
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot: failed.clone(),
            detail: "acknowledged save detail".into(),
        },
    ));
    assert!(model.notices.is_empty());
    let mut unrelated = failed;
    unrelated.revision += 1;
    unrelated.uirevision = unrelated.revision;
    model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
        AnnotationFailed {
            snapshot: unrelated,
            detail: "unrelated command failed".into(),
        },
    ));
    assert_eq!(model.notices.len(), 1);
    assert_eq!(model.notices.latest().unwrap().origin, Origin::Annotation);
    assert_eq!(
        model.notices.latest().unwrap().detail,
        "unrelated command failed"
    );
}

#[test]
fn save_reply_and_event_share_detail_independently_of_newer_display_frames() {
    for event_first in [false, true] {
        let mut model = bootstrapped();
        let mut failed = model.annotation.snapshot.clone().unwrap();
        failed.revision += 1;
        failed.uirevision = failed.revision;
        failed.ui.savegeneration = 1;
        failed.ui.savestatus = AnnotationSaveStatus::Failed;
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::AnnotationSave)
            .unwrap();
        let event = ApplicationEvent::AnnotationAnnotationFailed(AnnotationFailed {
            snapshot: failed.clone(),
            detail: "complete save detail\nlast line".into(),
        });
        if event_first {
            model.reduce_event(event.clone());
        }
        model.reduce_reply(
            correlation,
            Ok(ApplicationReply::AnnotationSave(failed.clone())),
        );
        let id = model.notices.latest().unwrap().id;
        model.reduce_event(event.clone());
        let notice = model.notices.latest().unwrap().clone();
        assert_eq!(notice.id, id);
        assert_eq!(notice.origin, Origin::AnnotationSave);
        assert_eq!(notice.detail, "complete save detail\nlast line");
        model.reduce_event(event.clone());
        assert_eq!(model.notices.latest().unwrap(), &notice);
        assert_eq!(
            model.annotation.snapshot.as_ref().unwrap().revision,
            failed.revision
        );
        model.notices.dismiss_all();
        model.reduce_event(event);
        assert!(model.notices.is_empty());
        // An actual later Save and document replacement each own a new terminal.
        for replacement in [false, true] {
            failed.revision += 2;
            failed.uirevision = failed.revision;
            if replacement {
                failed.inputdocumentepoch += 1;
            } else {
                failed.ui.savegeneration += 1;
            }
            model.reduce_event(ApplicationEvent::AnnotationAnnotationFailed(
                AnnotationFailed {
                    snapshot: failed.clone(),
                    detail: "complete save detail\nlast line".into(),
                },
            ));
            assert_eq!(
                model.notices.latest().unwrap().origin,
                Origin::AnnotationSave
            );
            assert_ne!(model.notices.latest().unwrap().id, id);
            model.notices.dismiss_all();
        }
    }
}

#[test]
fn reconnect_and_eviction_preserve_save_detail_and_acknowledgement() {
    let mut model = bootstrapped();
    let mut failed = model.annotation.snapshot.clone().unwrap();
    failed.revision += 1;
    failed.uirevision = failed.revision;
    failed.ui.savegeneration = 1;
    failed.ui.savestatus = AnnotationSaveStatus::Failed;
    let event = ApplicationEvent::AnnotationAnnotationFailed(AnnotationFailed {
        snapshot: failed.clone(),
        detail: "full native save failure".into(),
    });
    model.reduce_event(event.clone());
    let id = model.notices.latest().unwrap().id;
    let snapshots = bootstrap_snapshots()
        .into_iter()
        .map(|value| match value {
            ApplicationSnapshot::Annotation(_) => ApplicationSnapshot::Annotation(failed.clone()),
            other => other,
        })
        .collect();
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
        .unwrap();
    assert_eq!(
        model.notices.get(id).unwrap().detail,
        "full native save failure"
    );
    for generation in 1..=CAPACITY as u64 {
        model.notices.terminal(Origin::Provider, 0, generation, || {
            Some(failure("another query"))
        });
    }
    assert!(model.notices.get(id).is_none());
    let count = model.notices.len();
    model.reduce_event(event);
    assert_eq!(model.notices.len(), count);
    assert!(
        !model
            .notices
            .rows()
            .any(|row| row.origin == Origin::AnnotationSave)
    );
}

#[test]
fn local_sources_share_classification_without_sharing_recovery() {
    let mut model = bootstrapped();
    let save = ApplicationIntentEndpoint::AnnotationSave;
    let stop = ApplicationIntentEndpoint::TrainingStop;
    model.report_admission_error(save, UiError::busy("save unavailable"));
    model.report_admission_error(stop, UiError::busy("stop unavailable"));
    assert_eq!(model.notices.len(), 2);
    model.notices.dismiss_all();
    model.report_admission_error(save, UiError::busy("same save episode"));
    model.report_admission_error(stop, UiError::busy("same stop episode"));
    assert!(model.notices.is_empty());
    // Successful registration proves recovery for Save, leaving Stop acknowledged.
    let admitted = model.begin_intent(save).unwrap();
    model.abandon_intent(admitted);
    model.report_admission_error(save, UiError::busy("save unavailable again"));
    model.report_admission_error(stop, UiError::busy("stop still unavailable"));
    assert_eq!(model.notices.len(), 1);
    assert_eq!(
        model.notices.latest().unwrap().origin,
        Origin::Admission(save)
    );
    model.begin_admission(stop);
    model.report_admission_error(stop, UiError::busy("new stop attempt"));
    assert_eq!(model.notices.len(), 2);
}

#[test]
fn eligible_observations_build_one_payload_and_blocked_revisions_build_none() {
    let mut store = NoticeStore::default();
    let mut prepared = 0;
    store.ongoing(Origin::Provider, 9, 3);
    store.terminal(Origin::Provider, 9, 2, || panic!("stale"));
    store.terminal(Origin::Provider, 9, 3, || {
        prepared += 1;
        Some(failure("new"))
    });
    assert_eq!(prepared, 1);
    let id = store.latest().unwrap().id;
    store.get_mut(id).unwrap().content_version = u64::MAX;
    store.terminal(Origin::Provider, 9, 3, || panic!("no new version"));
    store.dismiss(id);
    store.terminal(Origin::Provider, 9, 3, || panic!("acknowledged"));
    store.terminal(Origin::Provider, 10, 1, || {
        prepared += 1;
        Some(failure("new owner"))
    });
    assert_eq!(prepared, 2);
    assert_ne!(store.latest().unwrap().id, id);
}

#[test]
fn acknowledged_and_bootstrap_sources_do_not_prepare_payloads() {
    let mut store = NoticeStore::default();
    store.begin_bootstrap();
    store.terminal(Origin::Provider, 0, 7, || {
        panic!("historical terminal text")
    });
    store.condition(Origin::Settings, true, || {
        panic!("historical condition text")
    });
    store.end_bootstrap();
    store.terminal(Origin::Provider, 0, 7, || {
        panic!("acknowledged terminal text")
    });
    store.condition(Origin::Settings, true, || {
        panic!("acknowledged condition text")
    });
    store.clear_condition(Origin::Settings);
    store.condition(Origin::Settings, true, || {
        warning("New episode", "new text")
    });
    store.dismiss_all();
    store.condition(Origin::Settings, true, || {
        panic!("dismissed condition text")
    });
}

#[test]
fn failed_bootstrap_keeps_every_installed_source_cursor_atomic() {
    let mut model = bootstrapped();
    let frontiers = |store: &NoticeStore| {
        store
            .frontiers
            .iter()
            .map(|slot| {
                (
                    slot.origin,
                    slot.owner,
                    slot.generation,
                    slot.observed,
                    slot.row,
                    slot.run.clone(),
                )
            })
            .collect::<Vec<_>>()
    };
    let before = frontiers(&model.notices);
    let settings = model.settings_snapshot.clone();
    let mut snapshots: Vec<_> = bootstrap_snapshots();
    let annotation_index = snapshots
        .iter()
        .position(|snapshot| matches!(snapshot, ApplicationSnapshot::Annotation(_)))
        .unwrap();
    let mut invalid = snapshots.remove(annotation_index);
    if let ApplicationSnapshot::Annotation(state) = &mut invalid {
        state.uirevision = state.revision + 1;
    }
    for snapshot in &mut snapshots {
        if let ApplicationSnapshot::Training(state) = snapshot {
            state.offers.revision += 10;
            state.offers.outcome = ProviderQueryOutcome::Failed;
            state.offers.detail = "uncommitted bootstrap failure".into();
        }
    }
    snapshots.push(invalid);
    assert!(
        model
            .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
            .is_err()
    );
    assert_eq!(frontiers(&model.notices), before);
    assert_eq!(model.settings_snapshot, settings);
    assert!(model.notices.is_empty());
}

#[test]
fn event_only_sources_seed_and_rebase_through_their_snapshot_owners() {
    let mut model = bootstrapped();
    let mut live = model.live_snapshot.clone().unwrap();
    let mut upscale = model.upscale_snapshot.clone().unwrap();
    let mut presentation = model.presentation.clone().unwrap();
    // The bootstrap seeded each source even though it carried no error detail.
    let fail = |model: &mut super::super::ApplicationModel,
                live: &LiveSnapshot,
                upscale: &UpscaleSnapshot,
                presentation: &PresentationState| {
        model.reduce_event(ApplicationEvent::LiveLiveFailed(LiveFailed {
            snapshot: live.clone(),
            detail: "live detail".into(),
        }));
        model.reduce_event(ApplicationEvent::UpscaleUpscaleFailed(UpscaleFailed {
            snapshot: upscale.clone(),
            detail: "upscale detail".into(),
            request: None,
            kind: UpscaleFailureKind::Failed,
        }));
        model.reduce_event(ApplicationEvent::PresentationPresentationFailed(
            PresentationFailed {
                snapshot: presentation.clone(),
                detail: "presentation detail".into(),
            },
        ));
    };
    fail(&mut model, &live, &upscale, &presentation);
    assert!(model.notices.is_empty());
    live.revision += 1;
    upscale.revision += 1;
    presentation.revision += 1;
    // A reply/state installation alone must not acknowledge new event-only detail.
    model
        .install_snapshot(ApplicationSnapshot::Live(live.clone()))
        .unwrap();
    model
        .install_snapshot(ApplicationSnapshot::Upscale(upscale.clone()))
        .unwrap();
    model
        .install_snapshot(ApplicationSnapshot::Presentation(presentation.clone()))
        .unwrap();
    fail(&mut model, &live, &upscale, &presentation);
    assert_eq!(model.notices.len(), 3);
    model.notices.dismiss_all();
    fail(&mut model, &live, &upscale, &presentation);
    assert!(model.notices.is_empty());
    let baseline: Vec<_> = bootstrap_snapshots();
    model
        .install_bootstrap(SCHEMA_FINGERPRINT, baseline)
        .unwrap();
    let lower_live = model.live_snapshot.clone().unwrap();
    let lower_upscale = model.upscale_snapshot.clone().unwrap();
    let lower_presentation = model.presentation.clone().unwrap();
    fail(&mut model, &lower_live, &lower_upscale, &lower_presentation);
    assert!(model.notices.is_empty());
    fail(&mut model, &live, &upscale, &presentation);
    assert_eq!(model.notices.len(), 3);
}

#[test]
fn source_capacity_rejects_new_slots_without_preparing_their_payloads() {
    let mut store = NoticeStore::default();
    for endpoint in 1..SOURCE_CAPACITY as u64 {
        store.terminal(Origin::Interaction(endpoint), 0, 1, || None);
    }
    assert_eq!(store.frontiers.len(), SOURCE_CAPACITY);
    store.condition(Origin::Editor(FeatureId::Train), true, || {
        panic!("unadmitted source payload")
    });
    assert_eq!(store.frontiers.len(), SOURCE_CAPACITY);
    assert_eq!(store.len(), 1);
    assert_eq!(store.latest().unwrap().origin, Origin::Protocol);
    store.dismiss_all();
    store.condition(Origin::Editor(FeatureId::Train), true, || {
        panic!("unadmitted source payload")
    });
    assert!(store.is_empty());
}

#[test]
fn presentation_tracks_rows_independently_of_source_and_copy_state() {
    let mut store = NoticeStore::default();
    let empty = store.presentation().clone();
    store.terminal(Origin::Provider, 0, 1, || None);
    store.clear_condition(Origin::Provider);
    store.dismiss(NoticeId(900));
    assert_eq!(store.presentation(), &empty);
    store.terminal(Origin::Provider, 0, 2, || Some(failure("complete\ntext")));
    let id = store.latest().unwrap().id;
    let inserted = store.presentation().clone();
    assert_ne!(inserted, empty);
    let row_content = store.get(id).unwrap().presentation().clone();
    let copy = store.begin_copy(id).unwrap();
    assert_eq!(
        store.get(id).unwrap().copy_text(),
        "Operation failed\n\ncomplete\ntext"
    );
    assert!(store.finish_copy(copy.clone(), true));
    store.terminal(Origin::Provider, 0, 2, || Some(failure("complete\ntext")));
    store.clear_condition(Origin::Provider);
    assert_eq!(store.presentation(), &inserted);
    assert_eq!(store.get(id).unwrap().presentation(), &row_content);
    store.dismiss(id);
    assert_ne!(store.presentation(), &inserted);
    assert!(!store.finish_copy(copy, false));
    let dismissed = store.presentation().clone();
    store.dismiss(id);
    assert_eq!(store.presentation(), &dismissed);
}

#[test]
fn presentation_handles_overflow_updates_and_independent_cloned_content() {
    let mut store = NoticeStore::default();
    for generation in 1..=CAPACITY as u64 + 1 {
        store.terminal(Origin::Provider, 0, generation, || Some(failure("row")));
    }
    let overflow = store.overflow.as_ref().unwrap().id;
    let content = store.overflow.as_ref().unwrap().presentation().clone();
    let presentation = store.presentation().clone();
    store.terminal(Origin::Provider, 0, CAPACITY as u64 + 2, || {
        Some(failure("row"))
    });
    assert_ne!(store.presentation(), &presentation);
    assert_eq!(store.overflow.as_ref().unwrap().id, overflow);
    assert_ne!(store.overflow.as_ref().unwrap().presentation(), &content);
    assert_eq!(store.overflow.as_ref().unwrap().occurrences, 2);
    store.dismiss(overflow);
    assert!(store.overflow.is_none());
    let mut branch = store.clone();
    assert_eq!(store.presentation(), branch.presentation());
    let generation = CAPACITY as u64 + 2;
    store.terminal(Origin::Provider, 0, generation, || {
        Some(failure("original"))
    });
    branch.terminal(Origin::Provider, 0, generation, || Some(failure("branch")));
    assert_eq!(
        store.latest().unwrap().content_version,
        branch.latest().unwrap().content_version
    );
    assert_ne!(store.presentation(), branch.presentation());
    assert_ne!(
        store.latest().unwrap().presentation(),
        branch.latest().unwrap().presentation()
    );
}

#[test]
fn model_failures_are_bounded_independent_and_keep_acknowledgement_and_presentation_tokens() {
    let mut store = NoticeStore::default();
    let mut fact = TrainingFailure {
        sessionid: "session".into(),
        modelid: 1,
        firstcause: 3,
        detail: "optimizer failed".into(),
    };
    store.training_failure(1, &fact, None);
    let first = store.latest().unwrap().id;
    let presentation = store.presentation().clone();
    store.training_failure(1, &fact, None);
    assert_eq!(store.presentation(), &presentation);
    store.dismiss(first);
    store.training_failure(1, &fact, None);
    assert!(store.is_empty());
    for model in 2..=TRAINING_MODEL_CAPACITY as u64 {
        fact.modelid = model;
        store.training_failure(1, &fact, None);
    }
    fact.modelid = 0;
    store.training_failure(1, &fact, None);
    assert_eq!(store.rows.len(), TRAINING_MODEL_CAPACITY);
    assert_eq!(
        store
            .frontiers
            .iter()
            .filter(|slot| matches!(slot.origin, Origin::TrainingModel(_)))
            .count(),
        TRAINING_MODEL_CAPACITY + 1
    );
    store.dismiss_all();
    store.begin_bootstrap();
    for model in 0..=TRAINING_MODEL_CAPACITY as u64 {
        fact.modelid = model;
        store.training_failure(1, &fact, None);
    }
    store.end_bootstrap();
    assert!(store.is_empty());
    fact.sessionid = "new-session".into();
    fact.modelid = 1;
    fact.firstcause = 1;
    store.training_failure(1, &fact, None);
    assert_eq!(store.rows.len(), 1);
    assert_eq!(store.latest().unwrap().origin, Origin::TrainingModel(0));
    let new_id = store.latest().unwrap().id;
    store.training_failure(1, &fact, Some("worker stopped"));
    let row = store.latest().unwrap();
    assert_eq!(row.id, new_id);
    assert_eq!(
        row.detail,
        "Session new-session · model 1\noptimizer failed\n\nworker stopped"
    );
    fact.firstcause = 2;
    store.training_failure(1, &fact, None);
    assert_eq!(store.rows.len(), 2);
    assert_eq!(
        store
            .frontiers
            .iter()
            .filter(|slot| matches!(slot.origin, Origin::TrainingModel(_)))
            .count(),
        TRAINING_MODEL_CAPACITY + 1
    );
}

#[test]
fn resumed_model_failures_use_native_operations_and_reconnect_baselines() {
    let mut store = NoticeStore::default();
    let fact = TrainingFailure {
        sessionid: "same-session".into(),
        modelid: 1,
        firstcause: 1,
        detail: "optimizer failed".into(),
    };
    store.begin_bootstrap();
    store.training_failure(4, &fact, None);
    store.end_bootstrap();
    assert!(store.is_empty());
    store.training_failure(5, &fact, None);
    let first = store.latest().unwrap().id;
    store.dismiss(first);
    store.begin_bootstrap();
    store.training_failure(5, &fact, None);
    store.end_bootstrap();
    assert!(store.is_empty());
    // Same native first cause in the same session, but a new Resume operation.
    store.begin_bootstrap();
    store.training_failure(6, &fact, None);
    store.end_bootstrap();
    assert_ne!(store.latest().unwrap().id, first);
    assert_eq!(store.len(), 1);
    store.dismiss_all();
    store.begin_bootstrap();
    store.training_failure(2, &fact, None);
    store.end_bootstrap();
    assert!(store.is_empty());
    store.training_failure(3, &fact, None);
    assert_eq!(store.len(), 1);
    assert_eq!(
        store
            .frontiers
            .iter()
            .filter(|slot| matches!(slot.origin, Origin::TrainingModel(_)))
            .count(),
        1
    );
}

#[test]
fn training_input_failure_is_retained_across_reply_and_event_ordering() {
    for event_first in [false, true] {
        let mut model = bootstrapped();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::TrainingStart)
            .unwrap();
        let mut running = model.workflow.training.clone().unwrap();
        running.revision += 1;
        running.activity = TrainingActivity::Local;
        running.local.active = true;
        running.local.generationfrontier += 1;
        running.local.terminal.generation = running.local.generationfrontier;
        running.local.terminal.outcome = ComputeOperationOutcome::Running;
        let mut failed = running.clone();
        failed.revision += 1;
        failed.activity = TrainingActivity::Idle;
        failed.local.active = false;
        failed.local.terminal.outcome = ComputeOperationOutcome::Failed;
        failed.local.terminal.detail =
            "compiled artifact does not match the configured square RGB resolution".into();
        let event = ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: failed.clone(),
        });
        if event_first {
            model.reduce_event(event.clone());
        }
        model.reduce_reply(correlation, Ok(ApplicationReply::TrainingStart(running)));
        model.reduce_event(event.clone());
        assert_eq!(model.notices.len(), 1);
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::Compute(FeatureId::Train)
        );
        assert_eq!(
            model.notices.latest().unwrap().detail,
            failed.local.terminal.detail
        );
        model.notices.dismiss_all();
        model.reduce_event(event);
        assert!(model.notices.is_empty());
    }
}

#[test]
fn training_active_at_bootstrap_reports_its_later_input_failure() {
    for restarted in [false, true] {
        for outcome in [
            ComputeOperationOutcome::Running,
            ComputeOperationOutcome::CancellationRequested,
        ] {
            let mut model = if restarted {
                bootstrapped()
            } else {
                crate::view_model::ApplicationModel::default()
            };
            if restarted {
                let mut previous = model.workflow.training.clone().unwrap();
                previous.revision += 1;
                previous.local.generationfrontier = 7;
                previous.local.terminal.generation = 7;
                previous.local.terminal.outcome = ComputeOperationOutcome::Failed;
                previous.local.terminal.detail = "previous native process".into();
                model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
                    snapshot: previous,
                }));
                model.notices.dismiss_all();
            }
            let snapshots = bootstrap_snapshots()
                .into_iter()
                .map(|mut snapshot| {
                    if let ApplicationSnapshot::Training(state) = &mut snapshot {
                        state.revision = 1;
                        state.activity = TrainingActivity::Local;
                        state.local.active = true;
                        state.local.generationfrontier = 1;
                        state.local.terminal.generation = 1;
                        state.local.terminal.outcome = outcome;
                    }
                    snapshot
                })
                .collect();
            model
                .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
                .unwrap();
            assert!(model.notices.is_empty());
            let mut snapshot = model.workflow.training.clone().unwrap();
            snapshot.revision += 1;
            snapshot.activity = TrainingActivity::Idle;
            snapshot.local.active = false;
            snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
            snapshot.local.terminal.detail = "compiled dataset resolution mismatch".into();
            let event = ApplicationEvent::TrainingTrainingChanged(TrainingChanged { snapshot });
            model.reduce_event(event.clone());
            assert_eq!(model.notices.len(), 1);
            assert_eq!(
                model.notices.latest().unwrap().detail,
                "compiled dataset resolution mismatch"
            );
            model.notices.dismiss_all();
            model.reduce_event(event);
            assert!(model.notices.is_empty());
        }
    }
}

#[test]
fn model_status_retains_process_status_and_advice_without_hiding_independent_process_errors() {
    for terminal_detail in [
        "local training exited with status 1: CUDA out of memory. Reduce batch size or training lanes to lower GPU memory use, then start again.",
        "local training terminated by signal 9",
    ] {
        let mut model = bootstrapped();
        let mut snapshot = model.workflow.training.clone().unwrap();
        snapshot.revision += 1;
        snapshot.local.generationfrontier += 1;
        snapshot.local.terminal.generation = snapshot.local.generationfrontier;
        snapshot.local.terminal.outcome = ComputeOperationOutcome::Running;
        let fact = TrainingFailure {
            sessionid: "session".into(),
            modelid: 1,
            firstcause: 1,
            detail: "CUDA out of memory\nfull optimizer cause".into(),
        };
        snapshot.sources.failures.push(fact.clone());
        let mut record = crate::view::metrics::tests::record();
        record.runid = fact.sessionid.clone();
        record.role = TrainingRecordRole::Terminal;
        record.progress.phase = TrainingPhase::Error;
        record.progress.sessionid = fact.sessionid.clone();
        record.progress.failure = Some(fact.clone());
        snapshot.metrics = Some(record);
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert_eq!(model.notices.len(), 1);
        let original = model.notices.latest().unwrap().clone();
        snapshot.revision += 1;
        snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
        snapshot.local.terminal.detail = terminal_detail.into();
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert_eq!(model.notices.len(), 1);
        let row = model.notices.latest().unwrap();
        assert_eq!(row.id, original.id);
        assert_eq!(
            row.detail,
            format!(
                "Session session · model 1\n{}\n\n{terminal_detail}",
                fact.detail
            )
        );
        assert!(row.content_version > original.content_version);
        let presentation = model.notices.presentation().clone();
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert_eq!(model.notices.presentation(), &presentation);
        let snapshots = bootstrap_snapshots()
            .into_iter()
            .map(|value| match value {
                ApplicationSnapshot::Training(_) => ApplicationSnapshot::Training(snapshot.clone()),
                other => other,
            })
            .collect();
        model
            .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
        assert_eq!(model.notices.presentation(), &presentation);
        model.notices.dismiss_all();
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert!(model.notices.is_empty());
        // A process-only failure still owns a Compute notification.
        snapshot.revision += 1;
        snapshot.local.generationfrontier += 1;
        snapshot.local.terminal.generation = snapshot.local.generationfrontier;
        snapshot.local.terminal.detail = "local training setup failed (exit status 126)".into();
        snapshot.metrics = None;
        snapshot.sources.failures.clear();
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert_eq!(model.notices.len(), 1);
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::Compute(FeatureId::Train)
        );
        assert_eq!(
            model.notices.latest().unwrap().detail,
            snapshot.local.terminal.detail
        );
        // Retaining a model failure does not suppress an independent terminal
        // with no current fatal record tying it to that model cause.
        model.notices.dismiss_all();
        snapshot.revision += 1;
        snapshot.local.generationfrontier += 1;
        snapshot.local.terminal.generation = snapshot.local.generationfrontier;
        snapshot.sources.failures.push(fact.clone());
        model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
            snapshot: snapshot.clone(),
        }));
        assert_eq!(model.notices.len(), 2);
        assert!(
            model
                .notices
                .rows()
                .any(|row| matches!(row.origin, Origin::TrainingModel(_))
                    && row.detail.contains(&fact.detail))
        );
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::Compute(FeatureId::Train)
        );
        assert_eq!(
            model.notices.latest().unwrap().detail,
            snapshot.local.terminal.detail
        );
    }
}
