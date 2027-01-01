//! Replay observations at the same typed boundary as a connected peer.
//! No jobs, cameras, or side effects are started by a capture.
use crate::generated::*;
use crate::view_model::ApplicationModel;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(super) enum Scene {
    Live,
    Preparing,
    Busy,
    Interrupted,
}

impl Scene {
    pub(super) fn parse(value: &str) -> Option<Self> {
        Some(match value {
            "live" => Self::Live,
            "preparing" => Self::Preparing,
            "busy" => Self::Busy,
            "interrupted" => Self::Interrupted,
            _ => return None,
        })
    }

    pub(super) fn install(self, model: &mut ApplicationModel) -> Result<(), &'static str> {
        if self == Self::Live {
            return catalog(model);
        }
        let mut snapshot = model
            .workflow
            .training
            .clone()
            .ok_or("missing training snapshot")?;
        if snapshot.local.active || snapshot.activity != TrainingActivity::Idle {
            return Err("training fixture requires an idle workspace");
        }
        let start = model
            .register_intent(request::TrainingStart(Train {}))
            .map_err(|_| "training start was refused")?;
        snapshot.revision += 1;
        snapshot.activity = TrainingActivity::Local;
        snapshot.metrics = None;
        let local = &mut snapshot.local;
        local.generationfrontier += 1;
        local.active = true;
        local.terminal.generation = local.generationfrontier;
        local.terminal.outcome = ComputeOperationOutcome::Running;
        local.progress.sequence += 1;
        local.progress.status = if self == Self::Preparing {
            "Synchronizing training GPUs and session"
        } else {
            "Training epoch 3 of 12"
        }
        .into();
        model.reduce_reply(
            start.record.correlation,
            Ok(ApplicationReply::TrainingStart(snapshot.clone())),
        );
        if self == Self::Interrupted {
            snapshot.revision += 1;
            snapshot.activity = TrainingActivity::Idle;
            snapshot.local.active = false;
            snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
            snapshot.local.terminal.detail = "Training interrupted while reading a batch".into();
            model.reduce_event(ApplicationEvent::TrainingTrainingChanged(TrainingChanged {
                snapshot,
            }));
        }
        Ok(())
    }
}

fn catalog(model: &mut ApplicationModel) -> Result<(), &'static str> {
    const CLASSES: [&str; 80] = [
        "Person",
        "Bicycle",
        "Car",
        "Motorcycle",
        "Airplane",
        "Bus",
        "Train",
        "Truck",
        "Boat",
        "Traffic light",
        "Fire hydrant",
        "Stop sign",
        "Parking meter",
        "Bench",
        "Bird",
        "Cat",
        "Dog",
        "Horse",
        "Sheep",
        "Cow",
        "Elephant",
        "Bear",
        "Zebra",
        "Giraffe",
        "Backpack",
        "Umbrella",
        "Handbag",
        "Tie",
        "Suitcase",
        "Frisbee",
        "Skis",
        "Snowboard",
        "Sports ball",
        "Kite",
        "Baseball bat",
        "Baseball glove",
        "Skateboard",
        "Surfboard",
        "Tennis racket",
        "Bottle",
        "Wine glass",
        "Cup",
        "Fork",
        "Knife",
        "Spoon",
        "Bowl",
        "Banana",
        "Apple",
        "Sandwich",
        "Orange",
        "Broccoli",
        "Carrot",
        "Hot dog",
        "Pizza",
        "Donut",
        "Cake",
        "Chair",
        "Couch",
        "Potted plant",
        "Bed",
        "Dining table",
        "Toilet",
        "TV",
        "Laptop",
        "Mouse",
        "Remote",
        "Keyboard",
        "Cell phone",
        "Microwave",
        "Oven",
        "Toaster",
        "Sink",
        "Refrigerator",
        "Book",
        "Clock",
        "Vase",
        "Scissors",
        "Teddy bear",
        "Hair drier",
        "Toothbrush",
    ];
    let mut snapshot = model.live_snapshot.clone().ok_or("missing Live snapshot")?;
    if snapshot.running || snapshot.heldcatalog.is_some() || snapshot.catalog.revision >= 5 {
        return Err("catalog fixture requires a clean workspace");
    }
    snapshot.revision += 1;
    snapshot.lifecyclerevision = snapshot.revision;
    snapshot.catalog.revision = 5;
    snapshot.catalog.domain = ClassReferenceDomain::Foreground;
    snapshot.catalog.rows = CLASSES.len() as u32;
    model.reduce_event(ApplicationEvent::LiveLiveChanged(LiveChanged { snapshot }));
    for (index, name) in CLASSES.into_iter().enumerate() {
        let cursor = model
            .next_live_catalog_page()
            .ok_or("catalog ended early")?;
        if cursor.row as usize != index || cursor.revision != 5 || cursor.offset != 0 {
            return Err("unexpected Live catalog cursor");
        }
        let query = model
            .register_intent(request::LiveReadCatalog(cursor.clone()))
            .map_err(|_| "catalog request was refused")?;
        model.live_catalog_page_submitted(cursor.clone());
        let page = LiveCatalogPage {
            slotmask: 1,
            next: (index + 1 < CLASSES.len()).then(|| LiveCatalogCursor {
                row: cursor.row + 1,
                ..cursor.clone()
            }),
            key: Some(LiveClassKey {
                catalog: cursor.revision,
                name: ClassName { value: name.into() },
            }),
            cursor,
            color: Some(AnnotationColor {
                hue: (index * 137 % 360) as f32,
                saturation: 0.75,
                value: 0.98,
            }),
            schema: ClassKeypointSchema {
                names: vec![],
                skeleton: vec![],
                horizontalflip: vec![],
                okssigmas: vec![],
            },
        };
        model.reduce_reply(
            query.record.correlation,
            Ok(ApplicationReply::LiveReadCatalog(page)),
        );
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn canonical_catalog_pages_reach_the_live_owner_without_a_pending_query() {
        assert_eq!(Scene::parse("other"), None);
        let mut model = crate::view_model::test_support::bootstrapped();
        Scene::parse("live").unwrap().install(&mut model).unwrap();
        assert_eq!(model.pending_count(), 0);
        assert!(model.next_live_catalog_page().is_none());
        assert_eq!(model.live_catalog_rows.len(), 80);
        assert_eq!(
            model.live_catalog_rows[79].key.as_ref().unwrap().name.value,
            "Toothbrush"
        );
        assert!(Scene::Live.install(&mut model).is_err());
    }

    #[test]
    fn training_observations_control_the_real_start_stop_and_terminal_state() {
        for name in ["preparing", "busy", "interrupted"] {
            let mut model = crate::view_model::test_support::bootstrapped();
            Scene::parse(name).unwrap().install(&mut model).unwrap();
            let running = name != "interrupted";
            assert_eq!(model.primary_action_active(FeatureId::Train), running);
            assert_eq!(model.compute_stop_available(FeatureId::Train), running);
            assert_eq!(model.pending_count(), 0);
            if !running {
                assert_eq!(model.notices.latest().unwrap().title, "Operation failed");
            }
        }
    }
}
