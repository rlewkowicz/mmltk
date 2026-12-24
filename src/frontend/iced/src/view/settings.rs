use crate::fluent_theme::Element;
use crate::generated::{self, ApplicationIntentEndpoint, SettingsLeafConstraint, UiSettingsState};
use crate::studio::layout;
use crate::view_model::ApplicationModel;

pub(crate) const PREFERENCES_SCROLL_ID: &str = "settings.preferences.scroll";
pub const CLOSE_ID: &str = "settings.close";
#[cfg(test)]
pub const RESET_ID: &str = "settings.reset";
pub const CANCEL_RESET_ID: &str = "settings.reset.cancel";
#[cfg(test)]
pub const CONFIRM_RESET_ID: &str = "settings.reset.confirm";

pub mod editor;
pub use editor::{EditCadence, EditSchedule, SettingsModel};

#[cfg(test)]
pub(crate) fn installed_settings_model() -> SettingsModel {
    let snapshot = crate::generated::application_snapshot_defaults()
        .unwrap()
        .into_iter()
        .find_map(|fact| match fact.value {
            crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
            _ => None,
        })
        .unwrap();
    let mut settings = SettingsModel::default();
    settings.install(&snapshot);
    settings
}

pub struct Component {
    state: SettingsModel,
    info_open: bool,
    applied_scale: f32,
    ui_scale_drag_active: bool,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            state: SettingsModel::default(),
            info_open: false,
            applied_scale: 1.0,
            ui_scale_drag_active: false,
        }
    }
}

impl Component {
    pub fn update(&mut self, message: Message) -> Result<Option<Outcome>, String> {
        match message {
            Message::UiScaleChanged(value) => {
                let outcome = update(&mut self.state, Message::UiScaleChanged(value))?;
                self.ui_scale_drag_active = true;
                Ok(outcome)
            }
            Message::UiScaleReleased | Message::ValueSubmitted => {
                self.apply_draft_scale();
                Ok(None)
            }
            Message::Close => {
                self.apply_draft_scale();
                update(&mut self.state, Message::Close)
            }
            message => update(&mut self.state, message),
        }
    }

    pub fn view<'a>(&'a self, model: &'a ApplicationModel) -> Element<'a, Message> {
        view(model, &self.state)
    }

    pub(crate) fn activate_layout(&self) {
        let draft = self.draft();
        layout::activate_appearance(
            draft.map_or("", |draft| draft.ui.layoutkey.as_str()),
            draft.is_none_or(|draft| draft.ui.darkmode),
        );
    }

    pub fn state(&self) -> &SettingsModel {
        &self.state
    }

    pub fn state_mut(&mut self) -> &mut SettingsModel {
        &mut self.state
    }

    pub fn draft(&self) -> Option<&crate::generated::GuiSettingsState> {
        self.state.draft.as_ref()
    }

    pub fn install(&mut self, snapshot: &crate::generated::SettingsUiState) {
        self.state.install(snapshot);
        if !self.ui_scale_drag_active {
            self.sync_applied_scale();
        }
    }

    pub fn settle_success(&mut self, snapshot: &crate::generated::SettingsUiState) {
        self.state.settle_success(snapshot);
        if !self.ui_scale_drag_active {
            self.sync_applied_scale();
        }
    }

    pub fn settle_failure(&mut self, snapshot: Option<&crate::generated::SettingsUiState>) {
        self.state.settle_failure(snapshot);
        self.ui_scale_drag_active = false;
        self.sync_applied_scale();
    }

    pub fn settle_reset(&mut self, authoritative: Option<&crate::generated::SettingsUiState>) {
        let Some(snapshot) = authoritative else {
            // A refused reset has no authority to discard an independent edit.
            self.state.save_failed = true;
            return;
        };
        self.state.settle_failure(Some(snapshot));
        self.state.save_failed = false;
        self.ui_scale_drag_active = false;
        self.sync_applied_scale();
    }

    pub fn reset_transport(&mut self) {
        self.state.reset_transport();
        self.applied_scale = 1.0;
        self.ui_scale_drag_active = false;
    }

    pub fn has_local_edits(&self) -> bool {
        self.state.has_local_edits()
    }

    pub fn open_info(&mut self, open: bool) {
        self.info_open = open;
    }

    pub fn info_open(&self) -> bool {
        self.info_open
    }

    pub fn open(&mut self) {
        self.info_open = false;
        self.state.open = true;
    }

    pub fn is_open(&self) -> bool {
        self.info_open || self.state.open
    }

    pub fn reset_confirmation(&self) -> bool {
        self.state.reset_confirmation
    }

    pub fn applied_scale(&self) -> f32 {
        self.applied_scale
    }

    fn apply_draft_scale(&mut self) {
        self.ui_scale_drag_active = false;
        self.sync_applied_scale();
    }

    fn sync_applied_scale(&mut self) {
        self.applied_scale = self
            .state
            .draft
            .as_ref()
            .map_or(1.0, |draft| draft.ui.uiscale);
    }
}

#[derive(Debug, Clone)]
pub enum Message {
    LayoutChanged(String),
    DarkModeChanged(bool),
    PerformanceChanged(bool),
    TooltipsChanged(bool),
    TooltipDelayChanged(i32),
    UiScaleChanged(f32),
    UiScaleReleased,
    ValueSubmitted,
    FontSizeChanged(f32),
    SecondaryFontSizeChanged(f32),
    MonoFontSizeChanged(f32),
    TextInputFontSizeChanged(f32),
    DebounceElapsed(u64),
    ResetRequested,
    ResetConfirmed,
    ResetCancelled,
    Close,
}

#[derive(Debug, Clone)]
pub enum Outcome {
    SettingsEdited(EditSchedule),
    DebounceElapsed,
    ResetRequested,
    Closed,
}

pub fn update(state: &mut SettingsModel, message: Message) -> Result<Option<Outcome>, String> {
    match message {
        Message::LayoutChanged(key) => {
            if layout::resolve(&key).key != key {
                return Err("That workspace layout is no longer available.".to_owned());
            }
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uilayoutkey(draft, key)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::DarkModeChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uidarkmode(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::PerformanceChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uishowworkspaceperformance(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::TooltipsChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uishowtooltips(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::TooltipDelayChanged(value) => {
            if !state
                .draft
                .as_ref()
                .is_some_and(|draft| draft.ui.showtooltips)
            {
                return Ok(None);
            }
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uitooltipdelayms(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::UiScaleChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uiuiscale(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::UiScaleReleased | Message::ValueSubmitted => {}
        Message::FontSizeChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uifontsize(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::SecondaryFontSizeChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uisecondaryfontsize(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::MonoFontSizeChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uimonofontsize(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::TextInputFontSizeChanged(value) => {
            return state
                .edit(EditCadence::Debounced, |draft| {
                    crate::generated::edit_uitextinputfontsize(draft, value)
                })
                .map(|schedule| Some(Outcome::SettingsEdited(schedule)));
        }
        Message::DebounceElapsed(generation) => {
            return Ok(state
                .debounce
                .expire(generation)
                .then_some(Outcome::DebounceElapsed));
        }
        Message::ResetRequested => state.reset_confirmation = true,
        Message::ResetConfirmed => {
            state.reset_confirmation = false;
            return Ok(Some(Outcome::ResetRequested));
        }
        Message::ResetCancelled => state.reset_confirmation = false,
        Message::Close => {
            state.close();
            return Ok(Some(Outcome::Closed));
        }
    }
    Ok(None)
}

/// Keep the value editor and slider on the same native field. The scale
/// readout edits a percentage while its slider and stored value use a ratio.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Adjustment {
    change: fn(f32) -> Message,
    pub(crate) factor: f32,
}

#[derive(Clone, Copy)]
pub(crate) struct Bounds {
    pub(crate) minimum: f32,
    pub(crate) maximum: f32,
}

#[derive(Clone, Copy)]
pub(crate) struct Editor {
    pub(crate) value: f32,
    pub(crate) displayed: f32,
    pub(crate) range: Option<Bounds>,
    pub(crate) adjustment: Adjustment,
}

pub(crate) struct Form<'a> {
    pub(crate) ui: &'a UiSettingsState,
    pub(crate) scale: Editor,
    pub(crate) primary: Editor,
    pub(crate) secondary: Editor,
    pub(crate) monospace: Editor,
    pub(crate) text: Editor,
}

impl<'a> Form<'a> {
    fn new(ui: &'a UiSettingsState, editable: bool) -> Self {
        let editor = |value: f32, constraint, change: fn(f32) -> Message, factor: f32| Editor {
            value,
            displayed: if factor == 1.0 {
                value
            } else {
                (value * factor * 100.0).round() / 100.0
            },
            range: crate::view_model::settings_constraint_bounds(constraint)
                .filter(|_| editable)
                .map(|(minimum, maximum)| Bounds { minimum, maximum }),
            adjustment: Adjustment { change, factor },
        };
        Self {
            ui,
            scale: editor(
                ui.uiscale,
                generated::constraint_uiuiscale(),
                Message::UiScaleChanged,
                100.0,
            ),
            primary: editor(
                ui.fontsize,
                generated::constraint_uifontsize(),
                Message::FontSizeChanged,
                1.0,
            ),
            secondary: editor(
                ui.secondaryfontsize,
                generated::constraint_uisecondaryfontsize(),
                Message::SecondaryFontSizeChanged,
                1.0,
            ),
            monospace: editor(
                ui.monofontsize,
                generated::constraint_uimonofontsize(),
                Message::MonoFontSizeChanged,
                1.0,
            ),
            text: editor(
                ui.textinputfontsize,
                generated::constraint_uitextinputfontsize(),
                Message::TextInputFontSizeChanged,
                1.0,
            ),
        }
    }
}

pub(crate) struct Preferences<'a> {
    pub(crate) form: Option<Form<'a>>,
    pub(crate) layouts: &'static [layout::Choice],
    pub(crate) selected: &'static str,
    pub(crate) delay: SettingsLeafConstraint,
    pub(crate) ready: bool,
    pub(crate) editable: bool,
    pub(crate) reset: bool,
    pub(crate) restoring: bool,
    pub(crate) failed: bool,
    pub(crate) saving: bool,
    pub(crate) queued: bool,
    pub(crate) submitted: bool,
    pub(crate) released: bool,
    pub(crate) close: bool,
}

impl crate::studio::Global for Preferences<'_> {}

pub fn view<'a>(model: &'a ApplicationModel, state: &'a SettingsModel) -> Element<'a, Message> {
    use crate::studio::settings as site;
    use site::Action;
    let editable = model.settings_edit_available();
    let queued = state.has_local_edits();
    let settings = Preferences {
        layouts: layout::choices(),
        selected: layout::resolve(
            state
                .draft
                .as_ref()
                .map_or("", |draft| draft.ui.layoutkey.as_str()),
        )
        .key
        .as_str(),
        form: state
            .draft
            .as_ref()
            .map(|draft| Form::new(&draft.ui, editable)),
        delay: generated::constraint_uitooltipdelayms(),
        ready: state.draft.is_some(),
        editable,
        reset: !queued && model.settings_reset_available(),
        restoring: model.has_pending(ApplicationIntentEndpoint::SettingsReset),
        failed: state.save_failed,
        saving: state.update_in_flight(),
        queued,
        submitted: true,
        released: true,
        close: true,
    };
    site::view(&site::State::default(), &settings).map(|action| match action {
        Action::SettingsLayout(key) => Message::LayoutChanged(key),
        Action::SettingsDarkMode(value) => Message::DarkModeChanged(value),
        Action::SettingsPerformance(value) => Message::PerformanceChanged(value),
        Action::SettingsTooltips(value) => Message::TooltipsChanged(value),
        Action::SettingsDelayChanged(value) => Message::TooltipDelayChanged(value),
        Action::SettingsAdjust(adjustment, value) => (adjustment.change)(value / adjustment.factor),
        Action::SettingsSlide(adjustment, value) => (adjustment.change)(value),
        Action::SettingsReleased => Message::UiScaleReleased,
        Action::SettingsSubmitted => Message::ValueSubmitted,
        Action::SettingsReset => Message::ResetRequested,
        Action::SettingsClose => Message::Close,
    })
}

pub(crate) struct ResetConfirmation {
    pub(crate) cancel: bool,
    pub(crate) confirm: bool,
}

impl crate::studio::Global for ResetConfirmation {}

pub fn reset_confirmation(available: bool) -> Element<'static, Message> {
    use crate::studio::reset_confirmation as site;
    let reset = ResetConfirmation {
        cancel: true,
        confirm: available,
    };
    site::view(&site::State::default(), &reset).map(|action| match action {
        site::Action::ResetCancel => Message::ResetCancelled,
        site::Action::ResetConfirm => Message::ResetConfirmed,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn settings_snapshot() -> crate::generated::SettingsUiState {
        crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(value) => Some(value),
                _ => None,
            })
            .unwrap()
    }

    fn another_scale(current: f32) -> f32 {
        let (minimum, maximum) =
            crate::view_model::settings_constraint_bounds(crate::generated::constraint_uiuiscale())
                .unwrap();
        if (current - minimum).abs() > f32::EPSILON {
            minimum
        } else {
            maximum
        }
    }

    #[test]
    fn layout_selection_handles_retired_keys_failed_saves_and_reset() {
        let initial = settings_snapshot();
        let mut saved = initial.clone();
        saved.settingsstate.ui.layoutkey = "retired/layout".into();
        let mut component = Component::default();
        component.install(&saved);
        component.activate_layout();
        assert_eq!(layout::active().key, layout::choices()[0].key);
        assert!(!component.has_local_edits());
        let retired = saved.settingsstate.ui.layoutkey.clone();
        assert!(
            component
                .update(Message::LayoutChanged(retired.clone()))
                .is_err()
        );
        assert!(!component.has_local_edits());
        let choice = &layout::choices().last().unwrap().key;
        component
            .update(Message::LayoutChanged(choice.clone()))
            .unwrap();
        component.activate_layout();
        assert_eq!(&layout::active().key, choice);
        assert!(component.has_local_edits());
        component.settle_failure(Some(&saved));
        component.activate_layout();
        assert_eq!(component.draft().unwrap().ui.layoutkey, retired);
        assert_eq!(layout::active().key, layout::choices()[0].key);
        component.settle_reset(Some(&initial));
        assert_eq!(
            component.draft().unwrap().ui.layoutkey,
            initial.settingsstate.ui.layoutkey
        );
        assert!(!component.has_local_edits());
    }

    #[test]
    fn every_rendered_slider_uses_its_typed_generated_constraint() {
        let constraints = [
            crate::generated::constraint_uiuiscale(),
            crate::generated::constraint_uifontsize(),
            crate::generated::constraint_uisecondaryfontsize(),
            crate::generated::constraint_uimonofontsize(),
            crate::generated::constraint_uitextinputfontsize(),
        ];
        for constraint in constraints {
            assert_ne!(constraint.stable_field_id, 0);
            let bounds = crate::view_model::settings_constraint_bounds(constraint)
                .expect("generated finite range");
            assert!(bounds.0 < bounds.1);
        }
    }

    #[test]
    fn pending_settings_mutation_keeps_the_modal_constructible() {
        let snapshots = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| fact.value)
            .collect();
        let mut model = crate::view_model::ApplicationModel::default();
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
        let mut settings = SettingsModel::default();
        settings.install(model.settings_snapshot.as_ref().unwrap());
        settings
            .edit(EditCadence::Immediate, |draft| {
                crate::generated::edit_uidarkmode(draft, true)
            })
            .unwrap();
        drop(view(&model, &settings));
        assert!(settings.has_local_edits() || model.native_settings_unsettled());
    }

    #[test]
    fn tooltip_preferences_keep_the_delay_during_disable_failure_and_reset() {
        let defaults = settings_snapshot();
        let mut component = Component::default();
        component.install(&defaults);
        assert!(component.draft().unwrap().ui.showtooltips);
        assert_eq!(component.draft().unwrap().ui.tooltipdelayms, 1000);
        component.update(Message::TooltipDelayChanged(0)).unwrap();
        component.update(Message::TooltipsChanged(false)).unwrap();
        assert!(
            component
                .update(Message::TooltipDelayChanged(95))
                .unwrap()
                .is_none()
        );
        let mut saved = defaults.clone();
        saved.settingsstate.ui = component.draft().unwrap().ui.clone();
        let edits = component.state_mut().take_request([true; 3]).unwrap();
        assert!(
            edits
                .updates
                .contains(&crate::generated::update_uitooltipdelayms(0))
        );
        assert!(
            edits
                .updates
                .contains(&crate::generated::update_uishowtooltips(false))
        );
        component.settle_success(&saved);
        component.update(Message::TooltipsChanged(true)).unwrap();
        assert_eq!(component.draft().unwrap().ui.tooltipdelayms, 0);
        component.state_mut().take_request([true; 3]).unwrap();
        component.settle_failure(Some(&saved));
        assert!(!component.draft().unwrap().ui.showtooltips);
        assert_eq!(component.draft().unwrap().ui.tooltipdelayms, 0);
        component.settle_reset(Some(&defaults));
        assert_eq!(component.draft().unwrap().ui, defaults.settingsstate.ui);
    }

    #[test]
    fn show_fps_retains_the_canonical_debounced_setting() {
        let mut settings = installed_settings_model();
        let original = settings.draft.as_ref().unwrap().ui.showworkspaceperformance;
        let outcome = update(&mut settings, Message::PerformanceChanged(!original)).unwrap();
        assert!(matches!(
            outcome,
            Some(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
        ));
        assert_eq!(
            settings.draft.as_ref().unwrap().ui.showworkspaceperformance,
            !original
        );
        assert_eq!(crate::workspace_fps::enabled(&settings), !original);
    }

    #[test]
    fn ui_scale_drag_previews_the_draft_and_release_applies_it_once() {
        let snapshot = settings_snapshot();
        let mut component = Component::default();
        component.install(&snapshot);
        let original = component.applied_scale();
        let changed = another_scale(original);

        assert!(matches!(
            component.update(Message::UiScaleChanged(changed)).unwrap(),
            Some(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
        ));
        assert_eq!(component.draft().unwrap().ui.uiscale, changed);
        assert_eq!(component.applied_scale(), original);
        assert!(component.ui_scale_drag_active);

        assert!(
            component
                .update(Message::UiScaleReleased)
                .unwrap()
                .is_none()
        );
        assert_eq!(component.applied_scale(), changed);
        assert!(!component.ui_scale_drag_active);
        assert!(
            component
                .update(Message::UiScaleReleased)
                .unwrap()
                .is_none()
        );
        assert_eq!(component.applied_scale(), changed);
    }

    #[test]
    fn close_applies_a_pending_keyboard_scale_edit() {
        let snapshot = settings_snapshot();
        let mut component = Component::default();
        component.install(&snapshot);
        component.open();
        let changed = another_scale(component.applied_scale());
        component.update(Message::UiScaleChanged(changed)).unwrap();

        assert!(matches!(
            component.update(Message::Close).unwrap(),
            Some(Outcome::Closed)
        ));
        assert_eq!(component.applied_scale(), changed);
        assert!(!component.is_open());
        assert!(!component.ui_scale_drag_active);
    }

    #[test]
    fn settlements_rebase_scale_without_overwriting_an_active_drag() {
        let snapshot = settings_snapshot();
        let mut component = Component::default();
        component.install(&snapshot);
        let original = component.applied_scale();
        let changed = another_scale(original);
        component.update(Message::UiScaleChanged(changed)).unwrap();

        component.settle_success(&snapshot);
        assert_eq!(component.draft().unwrap().ui.uiscale, changed);
        assert_eq!(component.applied_scale(), original);

        component.settle_failure(Some(&snapshot));
        assert_eq!(component.draft().unwrap().ui.uiscale, original);
        assert_eq!(component.applied_scale(), original);
        assert!(!component.ui_scale_drag_active);

        let mut settled = snapshot.clone();
        settled.settingsstate.ui.uiscale = changed;
        component.settle_success(&settled);
        assert_eq!(component.draft().unwrap().ui.uiscale, changed);
        assert_eq!(component.applied_scale(), changed);
    }

    #[test]
    fn reset_install_and_transport_reset_rebase_draft_and_applied_scale() {
        let snapshot = settings_snapshot();
        let mut component = Component::default();
        component.install(&snapshot);
        let changed = another_scale(component.applied_scale());
        let original_scale = component.applied_scale();
        let mut reset = snapshot;
        reset.settingsstate.ui.uiscale = changed;

        component.settle_reset(Some(&reset));
        assert_eq!(component.draft().unwrap().ui.uiscale, changed);
        assert_eq!(component.applied_scale(), changed);

        let edit = |component: &mut Component| {
            let Some(Outcome::SettingsEdited(EditSchedule::Debounce(generation))) = component
                .update(Message::UiScaleChanged(original_scale))
                .unwrap()
            else {
                panic!("expected a settings deadline")
            };
            generation
        };
        let before_reset = edit(&mut component);
        component.settle_reset(Some(&reset));
        assert!(
            component
                .update(Message::DebounceElapsed(before_reset))
                .unwrap()
                .is_none()
        );
        let previous = edit(&mut component);
        component.reset_transport();
        assert!(component.draft().is_none());
        assert_eq!(component.applied_scale(), 1.0);
        assert!(!component.ui_scale_drag_active);
        component.install(&reset);
        let current = edit(&mut component);
        assert_ne!(previous, current);
        assert!(
            component
                .update(Message::DebounceElapsed(previous))
                .unwrap()
                .is_none()
        );
        assert!(
            component
                .update(Message::DebounceElapsed(before_reset))
                .unwrap()
                .is_none()
        );
        assert!(matches!(
            component.update(Message::DebounceElapsed(current)).unwrap(),
            Some(Outcome::DebounceElapsed)
        ));
        assert!(
            component
                .update(Message::DebounceElapsed(current))
                .unwrap()
                .is_none()
        );
    }
}
