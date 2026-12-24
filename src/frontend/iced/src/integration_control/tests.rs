use crate::application_codec::FromApplicationValue;
use crate::generated::{
    FeatureId, IntegrationControl, IntegrationControlKind as Kind, IntegrationControlReceipt,
};
use crate::integration_control::probe::ViewerDraw;
use crate::integration_control::retained::EXPLORE_CARD;
use crate::integration_control::{Controller, Message, Phase, initialize_reporting};
use crate::transport_connection::Connection;
use crate::view_model::ApplicationModel;
use iced::Rectangle;

pub(super) fn advance_receipt(sequence: u64) -> IntegrationControlReceipt {
    IntegrationControlReceipt {
        kind: Kind::Advance,
        sequence,
        progress: 0,
        failureline: 0,
        failure: String::new(),
        readgeneration: 0,
        compiledindex: 0,
    }
}

fn published_control(
    controller: &mut Controller,
    connection: &mut Connection,
) -> IntegrationControl {
    controller.publish_control(connection);
    let mut result = None;
    connection
        .flush(
            || 4,
            |bytes| {
                let envelope = crate::protocol::decode_envelope(bytes).unwrap();
                assert_eq!(envelope.kind, "IntegrationControl");
                let control = IntegrationControl::from_application_value(envelope.payload).unwrap();
                assert!(result.replace(control).is_none(), "duplicate control");
                Ok(())
            },
        )
        .unwrap();
    result.expect("published control")
}

fn workflow_controller(scenario: &str) -> Controller {
    Controller::new(
        true,
        false,
        String::new(),
        String::new(),
        "512".into(),
        scenario.into(),
    )
}

#[test]
fn workflow_fixture_replies_advance_the_published_step() {
    use super::workflows::{Step, keypoints, live_review, live_screen, scratch};
    use live_review::Stage::{AwaitWriter, FailedWriter, TriggerWriter};
    use live_review::WriterGate;

    fn check(scenario: &str, steps: impl IntoIterator<Item = (Step, u32, Step)>) {
        let mut controller = workflow_controller(scenario);
        let (mut connection, _capture) = Connection::test_channel();
        let mut progress = 0;
        for (waiting, ordinal, next) in steps {
            controller.driver.phase = Phase::Workflows(waiting);
            let request = published_control(&mut controller, &mut connection).receipt;
            assert_eq!(request.kind, Kind::ArtifactMutationRequested);
            assert_eq!(request.sequence, 1);
            assert_eq!(request.compiledindex, ordinal);
            assert_eq!(request.readgeneration, 0);
            assert!(request.progress > progress);
            controller.publish_control(&mut connection);

            let reply = IntegrationControlReceipt {
                kind: Kind::ArtifactMutationReady,
                compiledindex: request.compiledindex,
                ..advance_receipt(request.sequence)
            };
            controller.receive_control(reply.clone()).unwrap();
            assert_eq!(controller.driver.phase, Phase::Workflows(next));
            assert_eq!(
                controller.receive_control(reply),
                Err("unexpected artifact mutation completion"),
            );
            assert_eq!(controller.driver.phase, Phase::Workflows(next));
            let resumed = published_control(&mut controller, &mut connection).receipt;
            assert_eq!(resumed.kind, Kind::Progress);
            assert_eq!((resumed.compiledindex, resumed.readgeneration), (0, 0));
            assert!(resumed.progress > request.progress);
            progress = resumed.progress;
        }
    }

    check(
        "workflows",
        (0..2).map(|index| {
            (
                Step::TrustedChartWheel(index),
                u32::from(index),
                Step::ChartWheelSettle(index, true),
            )
        }),
    );
    check(
        "live-screen-dma",
        (0..5).map(|index| {
            (
                Step::Screen(live_screen::Stage::AwaitFixture(index)),
                index,
                Step::Screen(live_screen::Stage::FixtureReady),
            )
        }),
    );
    for (scenario, offset) in [("keypoints", 0), ("live-screen-masks", 1)] {
        check(
            scenario,
            [
                (
                    Step::Review(AwaitWriter(WriterGate::Arm)),
                    offset,
                    Step::Review(TriggerWriter),
                ),
                (
                    Step::Review(AwaitWriter(WriterGate::Release)),
                    offset + 1,
                    Step::Review(FailedWriter),
                ),
            ],
        );
    }
    check(
        "scratch",
        [(
            Step::Scratch(scratch::Stage::AwaitMutation),
            0,
            Step::Scratch(scratch::Stage::SourceRemoved),
        )],
    );
    check(
        "keypoints",
        (0..5).map(|index| {
            (
                Step::Keypoints(keypoints::Stage::AwaitMutation(index)),
                index + 2,
                Step::Keypoints(keypoints::Stage::MutationReady(index)),
            )
        }),
    );
}

#[test]
fn fixture_receipts_preserve_sequence_direction_and_ordinal_failures() {
    use super::workflows::{Step, keypoints};
    let mut controller = workflow_controller("workflows");
    let waiting = Phase::Workflows(Step::TrustedChartWheel(1));
    controller.driver.phase = waiting.clone();
    let mut reply = IntegrationControlReceipt {
        kind: Kind::ArtifactMutationReady,
        compiledindex: 0,
        ..advance_receipt(1)
    };
    assert_eq!(
        controller.receive_control(reply.clone()),
        Err("unexpected artifact mutation completion"),
    );
    assert_eq!(controller.driver.phase, waiting);
    reply.compiledindex = 1;
    controller.driver.control_sequence = 2;
    assert_eq!(
        controller.receive_control(reply.clone()),
        Err("invalid capacity control identity"),
    );
    assert_eq!(controller.driver.phase, Phase::Failed);

    let mut controller = workflow_controller("workflows");
    controller.driver.phase = waiting;
    reply.kind = Kind::ArtifactMutationRequested;
    assert_eq!(
        controller.receive_control(reply.clone()),
        Err("invalid integration control policy"),
    );
    assert_eq!(controller.driver.phase, Phase::Failed);

    reply.kind = Kind::ArtifactMutationReady;
    for index in [0, u32::MAX] {
        let mut controller = workflow_controller("keypoints");
        controller.driver.phase =
            Phase::Workflows(Step::Keypoints(keypoints::Stage::AwaitMutation(index)));
        assert_eq!(
            controller.receive_control(reply.clone()),
            Err("artifact mutation order"),
        );
        assert_eq!(controller.driver.phase, Phase::Failed);
        assert_eq!(
            controller.driver.failure,
            "Uncorrelated artifact mutation completion",
        );
    }
    let mut controller = workflow_controller("keypoints");
    controller.driver.phase =
        Phase::Workflows(Step::Keypoints(keypoints::Stage::AwaitMutation(u32::MAX)));
    let (mut connection, _capture) = Connection::test_channel();
    let failure = published_control(&mut controller, &mut connection).receipt;
    assert_eq!(failure.kind, Kind::Failed);
    assert_eq!(failure.failure, "artifact mutation ordinal exhausted");
}

#[test]
fn fixture_publication_retries_when_outbound_capacity_returns() {
    use super::workflows::Step;
    use crate::transport_connection::OutboundSendError;
    let mut controller = workflow_controller("workflows");
    controller.driver.phase = Phase::Workflows(Step::TrustedChartWheel(1));
    let (mut connection, _capture) = Connection::test_channel();
    let progress = IntegrationControlReceipt {
        kind: Kind::Progress,
        progress: 5,
        ..advance_receipt(1)
    };
    loop {
        match connection.send_integration_control(progress.clone()) {
            Ok(_) => continue,
            Err(OutboundSendError::Capacity) => break,
            Err(error) => panic!("{error}"),
        }
    }
    controller.publish_control(&mut connection);
    connection.flush(|| 4, |_| Ok(())).unwrap();
    let request = published_control(&mut controller, &mut connection).receipt;
    assert_eq!(request.kind, Kind::ArtifactMutationRequested);
    assert_eq!((request.compiledindex, request.progress), (1, 6));
}

#[test]
fn visible_reads_and_screen_timing_remount_keep_their_control_kinds() {
    use super::workflows::{Step, live_screen};
    let mut controller = workflow_controller("live-screen");
    let (mut connection, _capture) = Connection::test_channel();
    for (phase, kind, index, generation) in [
        (
            Phase::AwaitVisibleReadArm(7),
            Kind::VisibleReadArmRequested,
            7,
            0,
        ),
        (
            Phase::VisibleReadRelease(7, 12),
            Kind::VisibleReadReleaseRequested,
            7,
            12,
        ),
        (
            Phase::Workflows(Step::Screen(live_screen::Stage::TimingReload)),
            Kind::Settled,
            0,
            0,
        ),
    ] {
        controller.driver.phase = phase;
        assert_eq!(controller.driver.running(), kind != Kind::Settled);
        let request = published_control(&mut controller, &mut connection).receipt;
        assert_eq!(
            (request.kind, request.compiledindex, request.readgeneration),
            (kind, index, generation),
        );
    }
    assert!(controller.receive_control(advance_receipt(2)).is_err());
}

#[test]
fn delivered_gallery_mouse_advances_placeholder_selection_for_the_current_driver() {
    let mut driver = Controller::new(
        true,
        false,
        String::new(),
        String::new(),
        "512".into(),
        String::new(),
    );
    driver.driver.phase = Phase::AwaitVisibleReadHover(5, 9);
    driver.update(Message::Scoped {
        generation: driver.driver.generation.wrapping_add(1),
        receipt: None,
        message: Box::new(Message::GalleryMouseDelivered),
    });
    assert_eq!(driver.driver.phase, Phase::AwaitVisibleReadHover(5, 9));
    driver.update(Message::Scoped {
        generation: driver.driver.generation,
        receipt: None,
        message: Box::new(Message::GalleryMouseDelivered),
    });
    assert_eq!(driver.driver.phase, Phase::VisibleReadSelect(5, 9));
}

#[test]
fn keyboard_completion_settles_only_the_current_scoped_workflow_request() {
    use super::workflows::Step;
    for (success, step, control) in [
        (
            true,
            Step::PrecisionReady(FeatureId::Train, 1),
            "train.gpu.precision.fp16",
        ),
        (
            false,
            Step::PrecisionReady(FeatureId::Train, 1),
            "train.gpu.precision.fp16",
        ),
        (true, Step::SystemCheck, crate::view::status::INFO_ID),
        (false, Step::PrepareExplore, crate::view::settings::CLOSE_ID),
    ] {
        let mut controller = Controller::new(
            true,
            false,
            String::new(),
            String::new(),
            "512".into(),
            String::new(),
        );
        let phase = Phase::Workflows(step);
        controller.driver.phase = phase.clone();
        controller.driver.activate_with_keyboard(control, true);
        controller.driver.keyboard.as_mut().unwrap().started = true;

        controller.update(Message::KeyboardActivated(success));
        controller.update(Message::Scoped {
            generation: controller.driver.generation.wrapping_add(1),
            receipt: None,
            message: Box::new(Message::KeyboardActivated(success)),
        });
        let pending = controller.driver.keyboard.as_ref().unwrap();
        assert_eq!(pending.control, control);
        assert!(pending.space && pending.started);
        assert_eq!(controller.driver.phase, phase);
        assert!(controller.driver.failure.is_empty());

        controller.update(Message::Scoped {
            generation: controller.driver.generation,
            receipt: None,
            message: Box::new(Message::KeyboardActivated(success)),
        });
        assert!(controller.driver.keyboard.is_none());
        assert_eq!(controller.driver.running(), success);
        if success {
            assert_eq!(controller.driver.phase, phase);
            assert!(controller.driver.failure.is_empty());
        } else {
            assert_eq!(controller.driver.phase, Phase::Failed);
            assert_eq!(
                controller.driver.failure,
                format!("Keyboard traversal or activation failed for {control}")
            );
        }
    }
}

#[test]
fn typed_capacity_commands_reject_duplicates_and_wrong_scenario() {
    for sequence in [1, 2] {
        let mut driver = Controller::new(
            true,
            false,
            String::new(),
            String::new(),
            "512".into(),
            "rapid".into(),
        );
        driver.driver.phase = Phase::AwaitCapacityArm;
        let receipt = IntegrationControlReceipt {
            kind: Kind::CapacityArmed,
            sequence,
            progress: 0,
            failureline: 0,
            failure: String::new(),
            readgeneration: 0,
            compiledindex: 0,
        };
        let result = driver.receive_control(receipt.clone());
        assert_eq!(result.is_ok(), sequence == 1);
        if sequence == 1 {
            assert!(matches!(driver.driver.phase, Phase::CapacityPublish));
            assert!(driver.receive_control(receipt).is_err());
        }
        assert!(matches!(driver.driver.phase, Phase::Failed));
    }
}

#[test]
fn destructive_profile_continues_viewer_completion_into_annotation() {
    initialize_reporting(false, false);
    for window_close in [false, true] {
        crate::presentation_surface::reset_test_releases();
        let mut driver = Controller::new(
            true,
            window_close,
            "source".into(),
            "compiled".into(),
            "512".into(),
            "terminal".into(),
        );
        driver.configure_session("terminal", String::new(), String::new());
        assert_eq!(driver.driver.session.scenario(0), Some(("terminal", false)));
        assert_eq!(driver.driver.session.scenario(1), None);
        assert!(driver.driver.reuse_compiled);
        driver.driver.phase = Phase::ViewerNoAspect;
        driver.probes.record_surface_draw(
            7,
            3,
            Some(ViewerDraw {
                crop: [0, 0, 512, 512],
                container: Rectangle::default(),
                image: Rectangle::default(),
                fit_revision: 1,
            }),
        );
        driver.update(Message::Located {
            input_area: None,
            control: "explore.detail.aspect".into(),
            bounds: Rectangle::default(),
        });
        assert!(matches!(driver.driver.phase, Phase::OpenAnnotation));
        assert!(driver.driver.running());
        assert!(
            driver.receive_control(advance_receipt(2)).is_err(),
            "viewer evidence cannot settle a destructive Annotation workflow"
        );
        let (mut model, _) = crate::view_model::test_support::explore_presentation();
        // This session explicitly requests the light appearance.
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .settingsstate
            .ui
            .darkmode = false;
        let source = crate::view_model::test_support::offered_explore().frame;
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.busy = false;
        snapshot.ui.documentrevision = 9;
        snapshot.inputdocumentepoch = 31;
        crate::view_model::test_support::annotation_offer(snapshot, 23);
        driver.driver.phase = Phase::AwaitAnnotation;
        let settings = crate::view::settings::SettingsModel::default();
        let router = crate::view::router::Router::default();
        drop(driver.advance(
            &model,
            &settings,
            1.0,
            &router,
            FeatureId::Annotate,
            None,
            false,
        ));
        assert_eq!(driver.driver.phase, Phase::AwaitAnnotation);
        driver.observe_annotation_open(
            crate::generated::AnnotationOpen {
                crop: source.content.clone(),
                target: source.extent.clone(),
                source,
            },
            31,
        );
        for (epoch, busy, publish, imported) in [
            (31, false, false, false),
            (32, false, false, false),
            (32, true, true, false),
            (32, false, false, true),
        ] {
            let snapshot = model.annotation.snapshot.as_mut().unwrap();
            snapshot.inputdocumentepoch = epoch;
            snapshot.busy = busy;
            if publish {
                crate::view_model::test_support::annotation_offer(snapshot, 24);
            }
            drop(driver.advance(
                &model,
                &settings,
                1.0,
                &router,
                FeatureId::Annotate,
                None,
                false,
            ));
            assert_eq!(driver.widgets.location_pending(), imported);
            assert_eq!(
                driver.driver.phase,
                if imported {
                    Phase::AnnotationTool {
                        revision: model
                            .annotation
                            .snapshot
                            .as_ref()
                            .unwrap()
                            .ui
                            .interactionrevision,
                        tool: crate::generated::AnnotationTool::Box,
                    }
                } else {
                    Phase::AwaitAnnotation
                }
            );
        }
    }
}

#[test]
fn quiet_failure_receipts_preserve_ui_error_kind_and_bounded_utf8() {
    for detail in [
        "inconsistent frame revision".to_owned(),
        "λ".repeat(crate::generated::INTEGRATION_FAILURE_MAX_BYTES),
    ] {
        initialize_reporting(false, false);
        let mut driver = Controller::new(
            true,
            false,
            String::new(),
            String::new(),
            String::new(),
            "quiet".into(),
        );
        let mut model = crate::view_model::test_support::bootstrapped();
        model.report_error(
            crate::view_model::notices::Origin::Protocol,
            crate::view_model::UiError::protocol(detail),
        );
        drop(driver.advance(
            &model,
            &crate::view::settings::SettingsModel::default(),
            1.0,
            &crate::view::router::Router::default(),
            FeatureId::Explore,
            None,
            false,
        ));
        assert_eq!(driver.driver.phase, Phase::Failed);
        assert!(driver.driver.failure.starts_with("Protocol: "));
        assert!(driver.driver.failure.len() <= crate::generated::INTEGRATION_FAILURE_MAX_BYTES);
        assert!(
            driver
                .driver
                .failure
                .is_char_boundary(driver.driver.failure.len())
        );
        let (mut connection, _capture) = crate::transport_connection::Connection::test_channel();
        let control = published_control(&mut driver, &mut connection);
        assert_eq!(control.receipt.failure, driver.driver.failure);
        assert_eq!(
            control.receipt.kind,
            crate::generated::IntegrationControlKind::Failed
        );
        assert!(crate::generated::integration_receipt_valid(
            &control.receipt
        ));
        let mut invalid = control.clone();
        invalid
            .receipt
            .failure
            .push_str(&"x".repeat(crate::generated::INTEGRATION_FAILURE_MAX_BYTES));
        assert!(invalid.encode().is_err());
        invalid = control;
        invalid.receipt.kind = crate::generated::IntegrationControlKind::Progress;
        invalid.receipt.failureline = 0;
        assert!(invalid.encode().is_err());
        invalid.receipt.kind = crate::generated::IntegrationControlKind::Advance;
        invalid.receipt.progress = 0;
        assert!(driver.receive_control(invalid.receipt).is_err());
        assert!(driver.driver.reporting.state_is_absent());
    }
    let mut disabled = Controller::new(
        false,
        false,
        String::new(),
        String::new(),
        String::new(),
        String::new(),
    );
    disabled
        .driver
        .fail_detail(|| panic!("disabled driver evaluated failure data"));
    assert!(disabled.driver.failure.is_empty());
}

#[test]
fn integration_phases_assign_bounded_progress_deadline_classes() {
    assert_eq!(Phase::AwaitBootstrap.deadline_class(), "startup");
    assert_eq!(Phase::AwaitCompileCompletion.deadline_class(), "work");
    assert_eq!(
        Phase::AwaitExploreDatasetReopen {
            revision: 1,
            frame_revision: 1,
        }
        .deadline_class(),
        "work"
    );
    assert_eq!(
        Phase::AwaitUpscale {
            kernel: 0,
            source_width: 1,
            source_height: 1,
            upscale_revision: 1,
            upscale_frame_revision: 1,
            presentation_revision: 1,
        }
        .deadline_class(),
        "work"
    );
    assert_eq!(Phase::AwaitPointer(1).deadline_class(), "work");
    assert_eq!(Phase::ViewerSquareBasic.deadline_class(), "work");
    for stage in 0..=3 {
        let first = Phase::CopyListSetup {
            stage,
            revision: 10,
        };
        let settled = Phase::CopyListSetup {
            stage,
            revision: 11,
        };
        assert_eq!(first.deadline_class(), "work");
        assert_eq!(settled.deadline_class(), "work");
        assert_ne!(first, settled);
        assert_eq!(
            settled,
            Phase::CopyListSetup {
                stage,
                revision: 11
            }
        );
    }
    assert_eq!(Phase::Complete.deadline_class(), "work");
    assert_eq!(Phase::AwaitSettings.deadline_class(), "interaction");
}

#[test]
fn inactive_controllers_do_not_observe_snapshots_or_consume_callbacks() {
    initialize_reporting(false, false);
    let mut model = ApplicationModel::default();
    model
        .install_bootstrap(
            crate::generated::SCHEMA_FINGERPRINT,
            crate::generated::application_snapshot_defaults()
                .expect("generated snapshots")
                .into_iter()
                .map(|fact| fact.value)
                .collect(),
        )
        .expect("bootstrap");
    let snapshot = model.explore.snapshot.as_mut().expect("Explore snapshot");
    snapshot.revision = 1;
    snapshot.order.visibleindices = vec![0, 1, 2];
    let settings = crate::view::settings::SettingsModel::default();
    let router = crate::view::router::Router::default();

    for phase in [Phase::Disabled, Phase::Complete, Phase::Failed] {
        let mut controller = Controller::new(
            false,
            false,
            String::new(),
            String::new(),
            String::new(),
            String::new(),
        );
        controller.driver.phase = phase;
        assert_eq!(
            controller
                .advance(
                    &model,
                    &settings,
                    2.0,
                    &router,
                    FeatureId::Explore,
                    None,
                    false
                )
                .units(),
            0
        );
        assert_eq!(controller.driver.input_scale, 1.0);
        assert!(controller.driver.reporting.state_is_absent());

        controller.widgets.begin_location();
        let phase = std::mem::discriminant(&controller.driver.phase);
        for message in [
            Message::Advance,
            Message::SurfaceDrawn {
                presentation_revision: 1,
                source_revision: 1,
                viewer: None,
            },
            Message::Located {
                input_area: None,
                control: EXPLORE_CARD.to_string(),
                bounds: Rectangle::default(),
            },
        ] {
            assert!(controller.update(message).is_none());
            assert_eq!(std::mem::discriminant(&controller.driver.phase), phase);
            assert!(controller.widgets.location_pending());
            assert!(controller.probes.draws().annotation.is_none());
        }
    }
}
