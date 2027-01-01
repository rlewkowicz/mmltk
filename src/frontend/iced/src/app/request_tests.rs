use super::*;
use crate::application_codec::{IntoApplicationValue, Value};
use crate::generated::{
    ApplicationErrorCategory, ApplicationSnapshot, ApplicationSystem, PredictPauseIntent,
    application_intent_system, application_snapshot_defaults, application_snapshot_system,
};
use crate::view_model::{ConnectionState, IntentRegistration, UiErrorKind, notices::Origin};

/// One real operation and its native result shape for each generated owner.
/// A new system must choose an operation before joining the acceptance matrix.
fn reserve(
    model: &mut ApplicationModel,
    snapshot: ApplicationSnapshot,
) -> (IntentRegistration, Value) {
    use ApplicationSnapshot::*;
    match snapshot {
        Settings(state) => (
            model.register_intent(request::SettingsReset(SettingsResetRequest {})),
            state.into_application_transport_value(),
        ),
        FileDialog(_) => {
            let fact = crate::generated::FILE_DIALOGS
                .iter()
                .find(|fact| fact.workflows.contains(&FeatureId::Train))
                .unwrap();
            model.register_dialog(fact, FeatureId::Train).unwrap();
            let active = crate::view_model::test_support::settings_dialog_admission(fact, 1, 2);
            let open = FileDialogOpen {
                target: active.target.clone(),
            };
            (
                model.register_intent(request::FileDialogOpen(open)),
                active.into_application_transport_value(),
            )
        }
        Dataset(state) => (
            model.register_intent(request::DatasetStop),
            state.into_application_transport_value(),
        ),
        Model(state) => (
            model.register_model_stop_intent(),
            state.into_application_transport_value(),
        ),
        Training(state) => (
            model.register_intent(request::TrainingStop(Train {})),
            state.into_application_transport_value(),
        ),
        Validation(state) => (
            model.register_intent(request::ValidationStop),
            state.into_application_transport_value(),
        ),
        ExportSystem(state) => (
            model.register_intent(request::ExportSystemStop),
            state.into_application_transport_value(),
        ),
        Predict(state) => (
            model.register_intent(request::PredictPause(PredictPauseIntent { paused: true })),
            state.into_application_transport_value(),
        ),
        Explore(state) => (
            model.register_intent(request::ExploreStop),
            state.into_application_transport_value(),
        ),
        Annotation(state) => (
            model.register_intent(request::AnnotationStop),
            state.into_application_transport_value(),
        ),
        Upscale(state) => {
            // A pending Stop is cleanup the viewer must finish on replacement.
            // Use Start to check that a disconnected operation is never replayed.
            let image = crate::view_model::test_support::validation_image_metadata();
            let start = crate::generated::UpscaleRequest {
                source: image.frame,
                document: image.document,
                kernel: crate::generated::UpscaleKernel::Default,
            };
            (
                model.register_intent(request::UpscaleStart(start)),
                state.into_application_transport_value(),
            )
        }
        Live(state) => (
            model.register_intent(request::LiveStop),
            state.into_application_transport_value(),
        ),
        Presentation(state) => (
            model.register_intent(request::PresentationSelect(state.selected.clone())),
            state.into_application_transport_value(),
        ),
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Delivery {
    Accepted,
    Rejected,
    Malformed,
    Saturated,
    Reconnected,
}

fn exercise(snapshot: ApplicationSnapshot, delivery: Delivery) {
    let owner = application_snapshot_system(&snapshot);
    let mut app = super::route_tests::installed_app();
    let (connection, _capture) = if delivery == Delivery::Saturated {
        super::tests::saturated_connection()
    } else {
        Connection::test_channel()
    };
    app.connection = Some(connection);
    let (registration, value) = reserve(&mut app.model, snapshot);
    let request = registration.as_ref().unwrap();
    let endpoint = request.endpoint;
    let correlation = request.record.correlation;
    let bytes = request.record.encode().unwrap();
    assert_eq!(application_intent_system(endpoint), owner);
    assert_eq!(app.model.pending_intent(correlation), Some(endpoint));
    let mut reservation = None;
    let admitted = app.submit_registered_intent(registration, |_, issued| {
        assert!(reservation.replace(issued).is_none());
    });
    assert_eq!(reservation, Some(correlation));
    let mut output = Vec::new();
    app.connection
        .as_ref()
        .unwrap()
        .capture_output(&mut output)
        .unwrap();
    // Ordered Annotation commands remain behind the queued input even under pressure.
    if delivery == Delivery::Saturated && owner != ApplicationSystem::Annotation {
        assert_eq!(admitted, None, "{endpoint:?}");
        assert!(!output.contains(&bytes));
        assert_eq!(app.model.pending_count(), 0);
        assert!(app.model.dialog_context().is_none());
        let failure = app.model.notices.latest().unwrap();
        assert_eq!(failure.origin, Origin::Admission(endpoint));
        assert_eq!(failure.kind, UiErrorKind::Busy);
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(value),
        });
        assert_eq!(app.model.pending_count(), 0);
        assert_eq!(
            app.model.notices.latest().unwrap().origin,
            Origin::Admission(endpoint)
        );
        return;
    }
    assert_eq!(admitted, Some(correlation));
    assert_eq!(output.last(), Some(&bytes));
    assert_eq!(output.iter().filter(|entry| **entry == bytes).count(), 1);
    let mut replacement_capture = None;
    if delivery == Delivery::Reconnected {
        drop(app.on_transport(TransportEvent::Disconnected("retired peer".into())));
        let (replacement, mut capture) = Connection::test_channel_with_epoch(2);
        drop(app.on_transport(TransportEvent::Connected(replacement)));
        assert_eq!(app.model.connection, ConnectionState::AwaitingBootstrap);
        assert_eq!(app.model.pending_count(), 0);
        drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
            input_epoch: 2,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots: crate::view_model::test_support::bootstrap_snapshots(),
        })));
        assert_eq!(app.model.connection, ConnectionState::Connected);
        capture.expect_empty();
        assert!(app.model.dialog_context().is_none());
        replacement_capture = Some(capture);
    }
    let reply = IntentReply {
        correlation,
        result: if matches!(delivery, Delivery::Rejected | Delivery::Reconnected) {
            Err(crate::protocol::ApplicationError {
                category: ApplicationErrorCategory::Failed,
                detail: "request refused".into(),
            })
        } else if delivery == Delivery::Malformed {
            Ok(Value::Null)
        } else {
            Ok(value)
        },
    };
    for _ in 0..2 {
        drop(app.on_transport(TransportEvent::IntentReply(reply.clone())));
        assert_eq!(app.model.pending_intent(correlation), None);
        let mut failures = app
            .model
            .notices
            .rows()
            .filter(|row| row.origin == Origin::Request(endpoint, correlation));
        if delivery == Delivery::Rejected {
            assert_eq!(failures.next().unwrap().detail, "request refused");
            assert!(app.model.dialog_context().is_none());
        } else if delivery == Delivery::Malformed {
            assert!(
                failures
                    .next()
                    .unwrap()
                    .detail
                    .starts_with("Invalid IntentReply: ")
            );
            assert!(app.model.dialog_context().is_none());
        }
        assert!(failures.next().is_none(), "{endpoint:?} {delivery:?}");
        assert!(
            !app.model
                .notices
                .rows()
                .any(|row| row.origin == Origin::Protocol),
            "{endpoint:?} {delivery:?}"
        );
    }
    if delivery == Delivery::Malformed {
        for _ in 0..2 {
            app.reduce_reply(IntentReply {
                correlation,
                result: Ok(Value::Bool(false)),
            });
        }
        let mut errors = app
            .model
            .notices
            .rows()
            .filter(|row| row.origin == Origin::Protocol);
        assert_eq!(
            errors.next().unwrap().detail,
            "IntentReply replay changed its result"
        );
        assert!(errors.next().is_none());
    }
    if let Some(mut capture) = replacement_capture {
        capture.expect_empty();
    }
}

#[test]
fn reservation_actions_require_an_issued_identity_and_precede_failed_sends() {
    let mut app = super::route_tests::installed_app();
    let prior = app.model.register_intent(request::DatasetStop).unwrap();
    let rejected = app.model.register_intent(request::DatasetStop);
    assert_eq!(
        app.submit_registered_intent(rejected, |_, _| panic!("unissued request")),
        None
    );
    assert_eq!(app.model.pending_count(), 1);
    let correlation = prior.record.correlation;
    assert_eq!(
        app.submit_registered_intent(Ok(prior), |workflow, issued| {
            assert_eq!(issued, correlation);
            workflow.train_continuation.cancel_needed = true;
        }),
        None
    );
    assert!(app.model.workflow.train_continuation.cancel_needed);
    assert_eq!(app.model.pending_count(), 0);
    assert_eq!(
        app.model.notices.latest().unwrap().origin,
        Origin::Transport
    );
    assert_eq!(app.model.connection, ConnectionState::Connected);
    let (connection, mut capture) = Connection::test_channel();
    app.connection = Some(connection);
    let replacement = app.submit_intent(request::DatasetStop).unwrap();
    assert_eq!(replacement, correlation + 1);
    assert_eq!(
        capture
            .expect_intent(ApplicationIntentEndpoint::DatasetStop)
            .correlation,
        replacement
    );
    app.reduce_reply(IntentReply {
        correlation,
        result: Ok(Value::Null),
    });
    assert_eq!(
        app.model.pending_intent(replacement),
        Some(ApplicationIntentEndpoint::DatasetStop)
    );
    capture.expect_empty();
}

#[test]
fn every_owner_settles_its_queued_operation_once() {
    for delivery in [
        Delivery::Accepted,
        Delivery::Rejected,
        Delivery::Malformed,
        Delivery::Saturated,
        Delivery::Reconnected,
    ] {
        for snapshot in application_snapshot_defaults().unwrap() {
            exercise(snapshot.value, delivery);
        }
    }
}
