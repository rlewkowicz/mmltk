use crate::fluent_theme::Element;
use crate::generated::{self, ApplicationIntentEndpoint, SettingsLeafConstraint, UiSettingsState};
use crate::studio::layout;
use crate::view_model::ApplicationModel;

/// Scroll identity of the preferences form.
pub(crate) const PREFERENCES_SCROLL_ID: &str = "settings.preferences.scroll";
/// Focus target for closing the settings surface.
pub const CLOSE_ID: &str = "settings.close";
#[cfg(test)]
pub const RESET_ID: &str = "settings.reset";
/// Safe initial focus target in reset confirmation.
pub const CANCEL_RESET_ID: &str = "settings.reset.cancel";
#[cfg(test)]
pub const CONFIRM_RESET_ID: &str = "settings.reset.confirm";

/// Tracks settings drafts, grouped changes and persistence scheduling.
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

/// Coordinates preference visibility, editing and applied display scale.
pub struct Component {
    /// Draft and pending settings changes shared by workflows.
    state: SettingsModel,
    /// Whether system information is displayed over the application.
    info_open: bool,
    /// Scale ratio currently applied to the shell.
    applied_scale: f32,
    /// Whether to defer visible scale changes until adjustment ends.
    ui_scale_drag_active: bool,
}

impl Default for Component {
    /// Start with closed panels, an empty editor and unit display scale.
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
    /// Stage preference input and apply pending scale on release, submission or close.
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

    /// Render preferences using this editor and current application availability.
    pub fn view<'a>(&'a self, model: &'a ApplicationModel) -> Element<'a, Message> {
        view(model, &self.state)
    }

    /// Activate the draft layout and appearance, defaulting to dark mode without settings.
    pub(crate) fn activate_layout(&self) {
        let draft = self.draft();
        layout::activate_appearance(
            draft.map_or("", |draft| draft.ui.layoutkey.as_str()),
            draft.is_none_or(|draft| draft.ui.darkmode),
        );
    }

    /// Borrow the settings editor shared by workspace views.
    pub fn state(&self) -> &SettingsModel {
        &self.state
    }

    /// Access the editor for workflow changes and persistence handling.
    pub fn state_mut(&mut self) -> &mut SettingsModel {
        &mut self.state
    }

    /// Borrow the current settings draft when installed.
    pub fn draft(&self) -> Option<&crate::generated::GuiSettingsState> {
        self.state.draft.as_ref()
    }

    /// Install a settings snapshot and synchronize scale unless adjustment is active.
    pub fn install(&mut self, snapshot: &crate::generated::SettingsUiState) {
        self.state.install(snapshot);
        self.sync_applied_scale();
    }

    /// Settle a successful update and synchronize scale outside an active drag.
    pub fn settle_success(&mut self, snapshot: &crate::generated::SettingsUiState) {
        self.state.settle_success(snapshot);
        self.sync_applied_scale();
    }

    /// Recover from a failed update and apply the resulting draft scale.
    pub fn settle_failure(&mut self, snapshot: Option<&crate::generated::SettingsUiState>) {
        self.state.settle_failure(snapshot);
        self.apply_draft_scale();
    }

    /// Replace queued edits on an authoritative reset or retain them and mark failure if the reply
    /// lacks settings.
    pub fn settle_reset(&mut self, authoritative: Option<&crate::generated::SettingsUiState>) {
        let Some(snapshot) = authoritative else {
            // A refused reset has no authority to discard an independent edit.
            self.state.save_failed = true;
            return;
        };
        self.state.replace_authoritative(Some(snapshot), false);
        self.apply_draft_scale();
    }

    /// Reset connection-bound editing, end any scale drag and restore the unit scale.
    pub fn reset_transport(&mut self) {
        self.state.reset_transport();
        self.applied_scale = 1.0;
        self.ui_scale_drag_active = false;
    }

    /// Report whether settings changes still await processing.
    pub fn has_local_edits(&self) -> bool {
        self.state.has_local_edits()
    }

    /// Set visibility of the system information surface.
    pub fn open_info(&mut self, open: bool) {
        self.info_open = open;
    }

    /// Report whether system information is currently shown.
    pub fn info_open(&self) -> bool {
        self.info_open
    }

    /// Open preferences in place of system information.
    pub fn open(&mut self) {
        self.info_open = false;
        self.state.open = true;
    }

    /// Report whether preferences or system information occupies the settings layer.
    pub fn is_open(&self) -> bool {
        self.info_open || self.state.open
    }

    /// Report whether confirmation is required before resetting preferences.
    pub fn reset_confirmation(&self) -> bool {
        self.state.reset_confirmation
    }

    /// Return the effective display ratio held steady during scale adjustment.
    pub fn applied_scale(&self) -> f32 {
        self.applied_scale
    }

    /// End scale adjustment and apply the current draft ratio.
    fn apply_draft_scale(&mut self) {
        self.ui_scale_drag_active = false;
        self.sync_applied_scale();
    }

    /// Copy the draft ratio or unit default unless a drag is active.
    fn sync_applied_scale(&mut self) {
        if self.ui_scale_drag_active {
            return;
        }
        self.applied_scale = self
            .state
            .draft
            .as_ref()
            .map_or(1.0, |draft| draft.ui.uiscale);
    }
}

/// Describes a preference interaction or scheduled persistence event.
#[derive(Debug, Clone)]
pub enum Message {
    /// Choose a compiled workspace layout.
    LayoutChanged(
        /// Requested layout key, rejected when no longer available.
        String,
    ),
    /// Change the workspace color scheme.
    DarkModeChanged(
        /// Whether dark appearance is requested.
        bool,
    ),
    /// Change the visibility of workspace performance information.
    PerformanceChanged(
        /// Whether the performance display should be shown.
        bool,
    ),
    /// Enable or disable tooltip presentation.
    TooltipsChanged(
        /// Whether controls should display tooltips.
        bool,
    ),
    /// Adjust the delay before showing enabled tooltips.
    TooltipDelayChanged(
        /// Requested delay in milliseconds, ignored when tooltips are disabled.
        i32,
    ),
    /// Stage a new display scale while holding the applied scale steady.
    UiScaleChanged(
        /// Requested scale ratio after converting any percentage input.
        f32,
    ),
    /// Apply the staged ratio when slider adjustment ends.
    UiScaleReleased,
    /// Apply pending scale after submission from a numeric field.
    ValueSubmitted,
    /// Adjust the primary interface text size.
    FontSizeChanged(
        /// Requested primary size in logical pixels.
        f32,
    ),
    /// Adjust the size of secondary interface text.
    SecondaryFontSizeChanged(
        /// Requested secondary size in logical pixels.
        f32,
    ),
    /// Adjust the size of fixed-width text.
    MonoFontSizeChanged(
        /// Requested monospace size in logical pixels.
        f32,
    ),
    /// Adjust the font used in text entry fields.
    TextInputFontSizeChanged(
        /// Requested text input size in logical pixels.
        f32,
    ),
    /// Notify the editor that a persistence timer fired.
    DebounceElapsed(
        /// Timer generation used to ignore obsolete expirations.
        u64,
    ),
    /// Open confirmation before requesting a settings reset.
    ResetRequested,
    /// Close confirmation and forward the reset request.
    ResetConfirmed,
    /// Dismiss confirmation while keeping current settings.
    ResetCancelled,
    /// Dismiss preferences and end any scale adjustment.
    Close,
}

/// Describes the next application action after handling preference input.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Arrange persistence for the accepted preference change.
    SettingsEdited(
        /// Timing returned by the underlying draft edit.
        EditSchedule,
    ),
    /// A current debounce interval expired and queued edits can be flushed.
    DebounceElapsed,
    /// Submit a reset after explicit confirmation.
    ResetRequested,
    /// Notify the application that preferences have closed.
    Closed,
}

/// Validate layout and preference changes, ignore stale timers and return any required follow-up.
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
    /// Construct the field's change message from a native numeric value.
    change: fn(f32) -> Message,
    /// Multiplier converting stored units to displayed units.
    pub(crate) factor: f32,
}

/// Describes an available numeric preference range in native units.
#[derive(Clone, Copy)]
pub(crate) struct Bounds {
    /// Smallest value offered by the preference control.
    pub(crate) minimum: f32,
    /// Largest value offered by the preference control.
    pub(crate) maximum: f32,
}

/// Pairs one preference slider with a numeric readout.
#[derive(Clone, Copy)]
pub(crate) struct Editor {
    /// Current setting in native slider units.
    pub(crate) value: f32,
    /// Readout value with scale percentages rounded to two decimals.
    pub(crate) displayed: f32,
    /// Editable limits, absent for locked or unconstrained controls.
    pub(crate) range: Option<Bounds>,
    /// Conversion and message constructor shared by both input methods.
    pub(crate) adjustment: Adjustment,
}

/// Projects editable appearance values from the installed UI settings.
pub(crate) struct Form<'a> {
    /// Borrowed UI preferences for switches and numeric controls.
    pub(crate) ui: &'a UiSettingsState,
    /// Display ratio slider with a percentage readout.
    pub(crate) scale: Editor,
    /// Size adjustment for ordinary interface text.
    pub(crate) primary: Editor,
    /// Size adjustment for secondary labels and details.
    pub(crate) secondary: Editor,
    /// Size adjustment for fixed-width interface text.
    pub(crate) monospace: Editor,
    /// Size adjustment for text entry controls.
    pub(crate) text: Editor,
}

impl<'a> Form<'a> {
    /// Pair native preference ranges with message constructors, withholding limits when editing is
    /// disabled.
    fn new(ui: &'a UiSettingsState, editable: bool) -> Self {
        let [scale, primary, secondary, monospace, text] = crate::view_model::preference_ranges();
        let editor = |value: f32,
                      range: Option<(f32, f32)>,
                      change: fn(f32) -> Message,
                      factor: f32| Editor {
            value,
            displayed: if factor == 1.0 {
                value
            } else {
                (value * factor * 100.0).round() / 100.0
            },
            range: range
                .filter(|_| editable)
                .map(|(minimum, maximum)| Bounds { minimum, maximum }),
            adjustment: Adjustment { change, factor },
        };
        Self {
            ui,
            scale: editor(ui.uiscale, scale, Message::UiScaleChanged, 100.0),
            primary: editor(ui.fontsize, primary, Message::FontSizeChanged, 1.0),
            secondary: editor(
                ui.secondaryfontsize,
                secondary,
                Message::SecondaryFontSizeChanged,
                1.0,
            ),
            monospace: editor(
                ui.monofontsize,
                monospace,
                Message::MonoFontSizeChanged,
                1.0,
            ),
            text: editor(
                ui.textinputfontsize,
                text,
                Message::TextInputFontSizeChanged,
                1.0,
            ),
        }
    }
}

/// Provides the preferences template with settings, actions and persistence feedback.
pub(crate) struct Preferences<'a> {
    /// Appearance controls when a draft has been installed.
    pub(crate) form: Option<Form<'a>>,
    /// Workspace layouts available from the active Studio catalog.
    pub(crate) layouts: &'static [layout::Choice],
    /// Resolved layout key including the fallback for an unavailable choice.
    pub(crate) selected: &'static str,
    /// Native constraint for tooltip delay in milliseconds.
    pub(crate) delay: SettingsLeafConstraint,
    /// Whether the settings draft is present.
    pub(crate) ready: bool,
    /// Whether the application allows preferences to change.
    pub(crate) editable: bool,
    /// Whether no local changes remain and reset is available.
    pub(crate) reset: bool,
    /// Whether an authoritative reset request is pending.
    pub(crate) restoring: bool,
    /// Whether the last settings operation reported failure.
    pub(crate) failed: bool,
    /// Whether an update is awaiting acknowledgement.
    pub(crate) saving: bool,
    /// Whether local changes remain unsettled.
    pub(crate) queued: bool,
    /// Whether numeric submission handling is available.
    pub(crate) submitted: bool,
    /// Whether slider release handling is available.
    pub(crate) released: bool,
    /// Whether the user can dismiss the preferences surface.
    pub(crate) close: bool,
}

impl crate::studio::Global for Preferences<'_> {}

/// Render preference controls and convert displayed percentage edits to stored scale ratios.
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

/// Exposes dismissal and confirmation permissions for restoring defaults.
pub(crate) struct ResetConfirmation {
    /// Whether to allow dismissal without resetting preferences.
    pub(crate) cancel: bool,
    /// Whether the current state permits restoring default settings.
    pub(crate) confirm: bool,
}

impl crate::studio::Global for ResetConfirmation {}

/// Render a cancellable prompt whose confirmation follows current reset availability.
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
