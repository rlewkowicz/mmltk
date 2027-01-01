use crate::generated::{self, FeatureId, GuiSettingsState, LiveSlotStatus};
use crate::studio::Weights;
use crate::view_model::ApplicationModel;
use std::fmt::Write;

/// Identifies a Live model by slot and a short selection caption.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct SlotChoice {
    /// Stable routing number independent of row position.
    pub(crate) slot: u32,
    /// Last path component of the model selection caption.
    pub(crate) name: String,
}

/// Combines a model choice with assigned crops and running status.
pub(crate) struct Row<'a> {
    /// Model identity supplied to slot and routing controls.
    pub(crate) choice: SlotChoice,
    /// One-based crop numbers and class restrictions, or full source for an uncropped primary slot.
    pub(crate) crops: String,
    /// Borrowed runtime status when a running slot matches.
    pub(crate) status: Option<&'a LiveSlotStatus>,
}

/// Lists configured models with available slot operations.
pub(crate) struct Slots<'a> {
    /// Configured models sorted by ascending slot number.
    pub(crate) rows: Vec<Row<'a>>,
    /// Slot currently exposed by the main Live model editor.
    pub(crate) selected: u32,
    /// Whether edits are permitted and a free slot exists.
    pub(crate) add: bool,
    /// Whether the selected slot is editable, unprotected and free of configured routes.
    pub(crate) remove: bool,
    /// Whether model slot controls accept edits.
    pub(crate) editable: bool,
    /// First unused number below capacity or the selected number when full.
    pub(crate) next: u32,
}

/// Reject removal of slot zero, protected slots and slots during running capture edits.
pub(super) fn removable(model: &ApplicationModel, slot: u32) -> bool {
    slot != 0
        && model
            .live_snapshot
            .as_ref()
            .is_none_or(|s| !s.running || s.capture.mode != generated::LiveCaptureMode::Editing)
        && model.live_protected_slots().get(slot as usize) != Some(&true)
}

impl<'a> Slots<'a> {
    /// Resolve installed capacity and draft models, preferring editor routes for captions and
    /// returning nothing without usable settings.
    pub(super) fn project(
        model: &'a ApplicationModel,
        settings: Option<&GuiSettingsState>,
        editor: Option<&super::crop_editor::Editor>,
        editable: bool,
    ) -> Option<Self> {
        let installed = model.settings_snapshot.as_ref()?;
        let settings = settings?;
        let live = &settings.workflows.live;
        let state = model.live_snapshot.as_ref().filter(|s| s.running);
        let mut rows = Vec::with_capacity(1 + live.othermodels.len());
        let selected = generated::project_model_settings(settings, FeatureId::Live)?;
        for (slot, selection) in std::iter::once((live.slot, selected)).chain(
            live.othermodels
                .iter()
                .map(|s| (s.slot, generated::project_live_model_settings(s))),
        ) {
            let caption = Weights::selection_caption(selection);
            let name = caption.rsplit('/').next().unwrap_or_default().to_owned();
            let mut crops = String::new();
            let mut add = |index: usize, route: &generated::LiveCropRoute| {
                if route.slot == slot {
                    if !crops.is_empty() {
                        crops.push_str(" · ");
                    }
                    let _ = write!(crops, "{}", index + 1);
                    if !route.classes.is_empty() {
                        let _ = write!(crops, " ({})", route.classes.join(", "));
                    }
                }
            };
            let full = if let Some(editor) = editor {
                editor
                    .routes()
                    .enumerate()
                    .for_each(|(i, route)| add(i, route));
                editor.routes().len() == 0
            } else {
                for (i, placement) in live.captureregions.iter().enumerate() {
                    add(i, &placement.route);
                }
                live.captureregions.is_empty()
            };
            if full && slot == 0 {
                crops.push_str("Full source");
            }
            rows.push(Row {
                choice: SlotChoice { slot, name },
                crops,
                status: state.and_then(|s| s.modelslots.iter().find(|s| s.slot == slot)),
            });
        }
        rows.sort_unstable_by_key(|row| row.choice.slot);
        let next = (0..installed.livemodelcapacity)
            .find(|&slot| !rows.iter().any(|row| row.choice.slot == slot));
        let removable = removable(model, live.slot)
            && !live
                .captureregions
                .iter()
                .any(|p| p.route.slot == live.slot);
        Some(Self {
            rows,
            selected: live.slot,
            add: editable && next.is_some(),
            remove: editable && removable,
            editable,
            next: next.unwrap_or(live.slot),
        })
    }

    /// Clone ordered slot identities for controls that do not need runtime status.
    pub(super) fn choices(&self) -> Vec<SlotChoice> {
        self.rows.iter().map(|row| row.choice.clone()).collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn remove_respects_hidden_phone_assignments_and_the_open_editor() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let state = model.live_snapshot.as_mut().unwrap();
        state.running = true;
        state.capture.source = generated::LiveSource::Phone;
        state.capture.mode = generated::LiveCaptureMode::WaitingForSource;
        state.capture.protectedslots[2] = true;
        assert!(!removable(&model, 2));
        assert!(removable(&model, 1));
        model.live_snapshot.as_mut().unwrap().capture.mode = generated::LiveCaptureMode::Editing;
        assert!(!removable(&model, 1));
        model.live_snapshot.as_mut().unwrap().running = false;
        assert!(removable(&model, 2));
        assert!(!removable(&model, 0));
    }
}
