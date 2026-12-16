use crate::fluent_theme::Element;
use crate::view::shared::controls::{self, button};
use crate::view_model::ApplicationModel;
use iced::widget::{column, container, row, scrollable, slider, space, text};
use iced::{Center, Fill, Length};

pub(crate) const PREFERENCES_SCROLL_ID: &str = "settings.preferences.scroll";
pub const CLOSE_ID: &str = "settings.close";
pub const RESET_ID: &str = "settings.reset";
pub const CANCEL_RESET_ID: &str = "settings.reset.cancel";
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

pub fn view<'a>(model: &'a ApplicationModel, state: &'a SettingsModel) -> Element<'a, Message> {
    let Some(draft) = state.draft.as_ref() else {
        return modal(
            "Settings",
            column![
                text(if state.save_failed {
                    "Settings could not be saved. See Status for details."
                } else {
                    "Waiting for settings…"
                }),
                button("Close")
                    .id(CLOSE_ID)
                    .focusable()
                    .on_press(Message::Close)
            ]
            .spacing(12)
            .into(),
        );
    };
    let ui = &draft.ui;
    let ui_scale =
        crate::view_model::settings_constraint_bounds(crate::generated::constraint_uiuiscale());
    let font_size =
        crate::view_model::settings_constraint_bounds(crate::generated::constraint_uifontsize());
    let secondary_font_size = crate::view_model::settings_constraint_bounds(
        crate::generated::constraint_uisecondaryfontsize(),
    );
    let mono_font_size = crate::view_model::settings_constraint_bounds(
        crate::generated::constraint_uimonofontsize(),
    );
    let text_input_font_size = crate::view_model::settings_constraint_bounds(
        crate::generated::constraint_uitextinputfontsize(),
    );
    let edit_available = state.draft.is_some() && model.settings_edit_available();
    let reset_available = !state.has_local_edits() && model.settings_reset_available();
    let delay_enabled = edit_available && ui.showtooltips;
    let delay = crate::view::workflow::fields::number_i32(
        "Tooltip delay (ms)",
        ui.tooltipdelayms,
        crate::generated::constraint_uitooltipdelayms(),
        delay_enabled,
        Message::TooltipDelayChanged,
    );
    let appearance = settings_group(
        "settings.group.appearance",
        "Appearance",
        column![
            controls::grid(140.0, 2)
                .push(
                    controls::toggle_cell(
                        "Dark mode",
                        ui.darkmode,
                        edit_available,
                        Message::DarkModeChanged,
                    )
                    .id("settings.dark_mode")
                )
                .push(
                    controls::toggle_cell(
                        "Show workspace FPS",
                        ui.showworkspaceperformance,
                        edit_available,
                        Message::PerformanceChanged,
                    )
                    .id("settings.show_fps")
                )
                .push(
                    controls::toggle_cell(
                        "Tooltips",
                        ui.showtooltips,
                        edit_available,
                        Message::TooltipsChanged,
                    )
                    .id("settings.show_tooltips")
                )
                .push(crate::view::modal::layer(delay_enabled, delay)),
            container(setting_control(
                "settings.ui_scale",
                "UI scale",
                ui.uiscale,
                ui_scale,
                edit_available,
                Message::UiScaleChanged,
                Some(Message::UiScaleReleased)
            ))
            .id("settings.ui_scale"),
        ]
        .spacing(8)
        .into(),
    );
    let typography = settings_group(
        "settings.group.typography",
        "Typography",
        column![
            container(setting_control(
                "settings.font_size",
                "Primary text",
                ui.fontsize,
                font_size,
                edit_available,
                Message::FontSizeChanged,
                None
            ))
            .id("settings.font_size"),
            container(setting_control(
                "settings.secondary_font_size",
                "Secondary text",
                ui.secondaryfontsize,
                secondary_font_size,
                edit_available,
                Message::SecondaryFontSizeChanged,
                None
            ))
            .id("settings.secondary_font_size"),
            container(setting_control(
                "settings.mono_font_size",
                "Monospace",
                ui.monofontsize,
                mono_font_size,
                edit_available,
                Message::MonoFontSizeChanged,
                None
            ))
            .id("settings.mono_font_size"),
            container(setting_control(
                "settings.text_input_font_size",
                "Text fields",
                ui.textinputfontsize,
                text_input_font_size,
                edit_available,
                Message::TextInputFontSizeChanged,
                None
            ))
            .id("settings.text_input_font_size"),
        ]
        .spacing(8)
        .into(),
    );
    let environment = settings_group(
        "settings.group.environment",
        "Environment",
        column![text("Firefox · hardware WebGPU · Wayland"),]
            .spacing(4)
            .into(),
    );
    let save_state = save_status(model, state);
    let footer = container(
        row![
            button("Reset GUI settings…")
                .id(RESET_ID)
                .focusable()
                .on_press_maybe(reset_available.then_some(Message::ResetRequested))
                .style(crate::fluent_theme::button_secondary),
            container(text(save_state))
                .center_x(Fill)
                .id("settings.save_state"),
            button("Close")
                .id(CLOSE_ID)
                .focusable()
                .on_press(Message::Close)
                .style(crate::fluent_theme::button_secondary),
        ]
        .spacing(8)
        .align_y(Center),
    )
    .id("settings.footer");
    let preferences = scrollable(
        column![appearance, typography, environment]
            .spacing(6)
            .padding([0, 4]),
    )
    .id(PREFERENCES_SCROLL_ID)
    .style(crate::fluent_theme::scrollable_default)
    .width(Fill)
    .height(Fill);
    crate::view::shared::modal(
        "settings.modal",
        520.0,
        column![
            text("Settings")
                .size(22)
                .font(crate::fluent_theme::HEADING_FONT),
            preferences,
            footer
        ]
        .spacing(10)
        .height(Length::Fill.max(420.0)),
    )
}

fn save_status(model: &ApplicationModel, state: &SettingsModel) -> &'static str {
    use crate::generated::ApplicationIntentEndpoint;
    if model.has_pending(ApplicationIntentEndpoint::SettingsReset) {
        "Restoring defaults…"
    } else if state.save_failed {
        "Save failed · see Status"
    } else if state.update_in_flight() {
        "Saving changes…"
    } else if state.has_local_edits() {
        "Changes queued"
    } else {
        "Settings saved"
    }
}

pub fn reset_confirmation(available: bool) -> Element<'static, Message> {
    modal(
        "Reset GUI settings?",
        column![
            text("Restore appearance, typography and all workflow settings to their defaults?"),
            row![
                button("Cancel")
                    .id(CANCEL_RESET_ID)
                    .focusable()
                    .on_press(Message::ResetCancelled),
                space::horizontal(),
                button("Restore defaults")
                    .id(CONFIRM_RESET_ID)
                    .focusable()
                    .on_press_maybe(available.then_some(Message::ResetConfirmed))
                    .style(crate::fluent_theme::button_danger),
            ]
            .spacing(8),
        ]
        .spacing(16)
        .into(),
    )
}

fn setting_control<'a>(
    id: &'static str,
    label: &'a str,
    value: f32,
    range: Option<(f32, f32)>,
    available: bool,
    on_change: fn(f32) -> Message,
    on_release: Option<Message>,
) -> Element<'a, Message> {
    let scale = on_release.is_some();
    let label = container(text(label))
        .id(format!("{id}.label"))
        .width(Length::Fixed(124.0));
    let factor = if scale { 100.0 } else { 1.0 };
    let unit = if scale { "%" } else { "px" };
    let displayed = if scale {
        (value * factor * 100.0).round() / 100.0
    } else {
        value
    };
    let input: Element<'a, Message> = if let Some((min, max)) = range.filter(|_| available) {
        let change = move |number| on_change(number / factor);
        iced_aw::number_input(&displayed, min * factor..=max * factor, change)
            .id(format!("{id}.input"))
            .typed_only(true)
            .on_submit(Message::ValueSubmitted)
            .padding([2, 5])
            .width(Fill)
            .into()
    } else {
        text(displayed.to_string()).into()
    };
    let readout = container(row![input, text(unit)].spacing(3).align_y(Center))
        .id(format!("{id}.value"))
        .width(76);
    let control = range.filter(|_| available).map(|(min, max)| {
        let control = slider(min..=max, value, on_change);
        if let Some(message) = on_release {
            control.step(0.01).on_release(message)
        } else {
            control
        }
    });
    if scale {
        column![row![label, space::horizontal(), readout].align_y(Center)]
            .push(control)
            .spacing(2)
            .into()
    } else {
        let track = control.map_or_else(|| Element::from(space::horizontal()), Element::from);
        row![label, track, readout]
            .spacing(8)
            .align_y(Center)
            .width(Fill)
            .into()
    }
}

fn settings_group<'a>(
    id: &'static str,
    title: &'static str,
    content: Element<'a, Message>,
) -> Element<'a, Message> {
    crate::view::shared::identified(id, crate::view::shared::card(title, "", content))
}

fn modal<'a>(title: &'a str, body: Element<'a, Message>) -> Element<'a, Message> {
    crate::view::shared::modal(
        "settings.modal",
        520.0,
        column![
            text(title).size(22).font(crate::fluent_theme::HEADING_FONT),
            body
        ]
        .spacing(16),
    )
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
    fn settings_footer_follows_queued_saving_failure_and_reset_settlement() {
        let model = crate::view_model::test_support::bootstrapped();
        let snapshot = model.settings_snapshot.as_ref().unwrap();
        let mut component = Component::default();
        component.install(snapshot);
        assert_eq!(save_status(&model, component.state()), "Settings saved");
        component.update(Message::FontSizeChanged(17.0)).unwrap();
        assert_eq!(save_status(&model, component.state()), "Changes queued");
        component.state_mut().take_request([true; 3]).unwrap();
        assert_eq!(save_status(&model, component.state()), "Saving changes…");
        component.settle_failure(Some(snapshot));
        assert_eq!(
            save_status(&model, component.state()),
            "Save failed · see Status"
        );
        component.settle_reset(Some(snapshot));
        assert_eq!(save_status(&model, component.state()), "Settings saved");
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
