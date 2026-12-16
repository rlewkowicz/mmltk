//! The root Status interaction group. Operation ownership remains in the model.
pub mod environment;
mod overlay;
#[cfg(test)]
mod tests;
use super::modal::Surface;
use crate::fluent_theme::{Element, Theme};
use crate::generated::{
    ApplicationSystem, FeatureId, application_intent_system, application_interaction_system,
};
use crate::view_model::notices::{
    CopyState, CopyToken, NoticeId, NoticeStore, Origin, Presentation, Severity,
};
use iced::widget::{column, container, keyed_column, row, scrollable, space, text};
use iced::{Center, Fill, Length};
use std::collections::HashMap;

pub const TRIGGER_ID: &str = "navigation.status";
pub const INFO_ID: &str = "navigation.system_info";
pub const INFO_WIDTH: f32 = 110.0;
pub const COMPACT_STATUS_WIDTH: f32 = 78.0;
pub const SETTINGS_ID: &str = "navigation.settings";
pub const CLOSE_ID: &str = "status.close";
pub const PANEL_ID: &str = "status.panel";
pub const SCROLL_ID: &str = "status.scroll";
pub const STATUS_WIDTH: f32 = 192.0;
pub const SETTINGS_WIDTH: f32 = 96.0;
pub const CONTROL_HEIGHT: f32 = 34.0;
fn source_label(origin: Origin) -> &'static str {
    use super::navigation::label;
    use ApplicationSystem as System;
    let system = match origin {
        Origin::Compute(feature)
        | Origin::InferenceCapacity(feature)
        | Origin::Model(feature)
        | Origin::Gpu(feature)
        | Origin::Editor(feature) => return label(feature),
        Origin::Request(endpoint, _) | Origin::Admission(endpoint) => {
            application_intent_system(endpoint)
        }
        Origin::Interaction(endpoint) => match application_interaction_system(endpoint) {
            Some(system) => system,
            None => return "Workspace input",
        },
        Origin::TrainingValidationCapacity
        | Origin::TrainingLimitation
        | Origin::TrainingSupport
        | Origin::TrainingModel(_)
        | Origin::Provider
        | Origin::Remote
        | Origin::Checkpoint
        | Origin::History
        | Origin::HistoryDropped
        | Origin::HistoryDroppedSaved
        | Origin::Chart
        | Origin::ChartSaved => System::Training,
        Origin::PredictionInspection | Origin::PredictionPreview | Origin::PredictionTotal => {
            System::Predict
        }
        Origin::LivePreview | Origin::LiveAssist => System::Live,
        Origin::Annotation | Origin::AnnotationSave => System::Annotation,
        Origin::Explore | Origin::ExploreExport => System::Explore,
        Origin::Dialog => System::FileDialog,
        Origin::Dataset => System::Dataset,
        Origin::Presentation => System::Presentation,
        Origin::Upscale => System::Upscale,
        Origin::Settings => System::Settings,
        Origin::Transport => return "Connection",
        Origin::Protocol => return "Protocol",
        Origin::Clipboard => return "Clipboard",
        Origin::Overflow => return "Status history",
    };
    match system {
        System::Training => label(FeatureId::Train),
        System::Validation => label(FeatureId::Validate),
        System::ExportSystem => label(FeatureId::Export),
        System::Predict => label(FeatureId::Predict),
        System::Explore => label(FeatureId::Explore),
        System::Annotation => label(FeatureId::Annotate),
        System::Live => label(FeatureId::Live),
        System::FileDialog => "File picker",
        System::Dataset => "Dataset",
        System::Model => "Model",
        System::Presentation => "Presentation",
        System::Upscale => "Upscale",
        System::Settings => "Settings",
    }
}
impl Severity {
    fn label(self) -> &'static str {
        match self {
            Self::Warning => "Warning",
            Self::Error => "Error",
        }
    }
}
#[cfg(any(target_arch = "wasm32", test))]
fn description(notice: &crate::view_model::notices::Notice) -> String {
    format!(
        "{} · {}\n{}\n\n{}",
        source_label(notice.origin),
        notice.severity.label(),
        notice.title,
        notice.detail
    )
}
impl CopyState {
    fn label(self) -> &'static str {
        match self {
            Self::Idle => "Copy details",
            Self::Pending => "Copying…",
            Self::Copied => "Copied",
            Self::Failed => "Copy failed",
        }
    }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Control {
    Trigger,
    SystemInfo,
    Settings,
    Close,
    Copy(NoticeId),
    Detail(NoticeId),
    Dismiss(NoticeId),
}
impl Control {
    fn row(id: NoticeId) -> [Self; 3] {
        [Self::Copy(id), Self::Detail(id), Self::Dismiss(id)]
    }
    fn header_actions(surface: Surface) -> &'static [Self] {
        match surface {
            Surface::Page => &[Self::SystemInfo, Self::Settings],
            Surface::Status => &[Self::Close],
            Surface::FileDialog | Surface::Settings | Surface::Reset => &[],
        }
    }
    fn style(
        self,
        theme: &Theme,
        status: iced::widget::button::Status,
        pulse: f32,
        alert: bool,
    ) -> iced::widget::button::Style {
        match self {
            Self::Trigger => alert_style(theme, pulse, alert),
            Self::Copy(_) => iced_fluent_theme::button::rounded::primary(theme, status),
            _ => crate::fluent_theme::button_secondary(theme, status),
        }
    }
    pub fn id(self) -> String {
        match self {
            Self::Trigger => TRIGGER_ID.into(),
            Self::SystemInfo => INFO_ID.into(),
            Self::Settings => SETTINGS_ID.into(),
            Self::Close => CLOSE_ID.into(),
            Self::Copy(id) => format!("status.{}.copy", id.0),
            Self::Detail(id) => format!("status.{}.detail", id.0),
            Self::Dismiss(id) => format!("status.{}.dismiss", id.0),
        }
    }
    #[cfg(target_arch = "wasm32")]
    pub fn name(self) -> String {
        match self {
            Self::Trigger => "Status notifications".into(),
            Self::SystemInfo => "System Info".into(),
            Self::Settings => "Settings".into(),
            Self::Close => "Close Status notifications".into(),
            Self::Copy(_) => CopyState::Idle.label().into(),
            Self::Detail(id) => format!("Notification {} detail", id.0),
            Self::Dismiss(id) => format!("Dismiss notification {}", id.0),
        }
    }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Opening {
    Mouse,
    Keyboard,
    Touch,
}
#[derive(Debug, Clone)]
pub enum Message {
    Activate(Control, Opening),
    Hover(bool),
    Close,
    Outside,
    Focused(Control, bool),
    FocusChecked {
        revision: u64,
        focused: Option<Control>,
    },
    Traverse(bool),
    CopyResolved {
        token: CopyToken,
        result: Result<(), iced::clipboard::Error>,
    },
    #[cfg(target_arch = "wasm32")]
    Environment(environment::State),
    SelectDetail(NoticeId, iced::widget::text_editor::Action),
    CopyDetail(NoticeId),
}
#[derive(Debug, Clone)]
struct Detail {
    present: bool,
    presentation: Presentation,
    content: iced::widget::text_editor::Content,
}
#[derive(Debug, Clone)]
pub struct Component {
    pub open: bool,
    pub environment: environment::State,
    pub focus: Option<Control>,
    opening: Option<Opening>,
    hover: bool,
    latch: bool,
    presentation: Option<Presentation>,
    order: Vec<NoticeId>,
    details: HashMap<NoticeId, Detail>,
}
impl Default for Component {
    fn default() -> Self {
        Self {
            open: false,
            environment: environment::State::default(),
            focus: None,
            opening: None,
            hover: false,
            latch: false,
            presentation: None,
            order: Vec::new(),
            details: HashMap::new(),
        }
    }
}
impl Component {
    pub(crate) fn foreground(
        &self,
        model: &crate::view_model::ApplicationModel,
        settings: &super::settings::Component,
    ) -> Surface {
        if self.open {
            Surface::Status
        } else {
            Surface::modal(model, settings)
        }
    }
    /// Reconcile only actual row changes; return a focus operation only when its row retired.
    pub fn sync(&mut self, notices: &NoticeStore) -> Option<Control> {
        if self.presentation.as_ref() == Some(notices.presentation()) {
            return None;
        }
        for detail in self.details.values_mut() {
            detail.present = false;
        }
        for notice in notices.rows() {
            let detail = self.details.entry(notice.id).or_insert_with(|| Detail {
                present: true,
                presentation: notice.presentation().clone(),
                content: iced::widget::text_editor::Content::with_text(&notice.detail),
            });
            detail.present = true;
            if &detail.presentation != notice.presentation() {
                detail.presentation = notice.presentation().clone();
                detail.content = iced::widget::text_editor::Content::with_text(&notice.detail);
            }
        }
        self.details.retain(|_, detail| detail.present);
        let mut fallback = match self.focus {
            Some(Control::Copy(id) | Control::Detail(id) | Control::Dismiss(id))
                if !self.details.contains_key(&id) =>
            {
                let index = self
                    .order
                    .iter()
                    .position(|owned| *owned == id)
                    .unwrap_or(0);
                let next = self
                    .order
                    .iter()
                    .skip(index + 1)
                    .find(|id| self.details.contains_key(*id))
                    .or_else(|| {
                        self.order[..index]
                            .iter()
                            .rev()
                            .find(|id| self.details.contains_key(*id))
                    });
                Some(next.copied().map_or(Control::Trigger, Control::Copy))
            }
            _ => None,
        };
        if notices.is_empty() {
            if self.open && self.hover_opened() {
                self.focus = None;
                fallback = None;
            }
            self.close();
        }
        if let Some(control) = fallback {
            self.focus = Some(control);
        }
        self.order.clear();
        self.order.extend(notices.rows().map(|notice| notice.id));
        self.presentation = Some(notices.presentation().clone());
        fallback
    }
    pub fn select_detail(&mut self, id: NoticeId, action: iced::widget::text_editor::Action) {
        if !action.is_edit()
            && let Some(detail) = self.details.get_mut(&id)
        {
            detail.content.perform(action);
            self.focus = Some(Control::Detail(id));
        }
    }
    pub fn copy_detail(&self, id: NoticeId) -> Option<String> {
        self.details.get(&id).map(|detail| {
            detail
                .content
                .selection()
                .unwrap_or_else(|| detail.content.text())
        })
    }
    pub fn hover_opened(&self) -> bool {
        self.opening.is_none()
    }
    pub fn close(&mut self) {
        self.open = false;
        self.latch = self.hover;
    }
    fn opens_on_entry(&self, nonempty: bool, rearmed: bool) -> bool {
        !self.open && (!self.latch || rearmed) && nonempty
    }
    pub fn hover(&mut self, inside: bool, nonempty: bool) {
        if inside == self.hover {
            return;
        }
        self.hover = inside;
        if !inside {
            self.latch = false;
            if matches!(self.opening, None | Some(Opening::Mouse)) {
                self.open = false;
            }
        } else if self.opens_on_entry(nonempty, false) {
            self.open = true;
            self.opening = None;
        }
        crate::integration_control::status::hover_transition(inside, self.open, self.latch);
    }
    pub fn activate(&mut self, opening: Opening, nonempty: bool) {
        if self.open && !matches!(self.opening, None | Some(Opening::Mouse)) {
            self.close();
        } else if nonempty {
            self.open = true;
            self.opening = Some(opening);
            self.latch = false;
        }
    }
    pub(crate) fn contains_control(&self, surface: Surface, control: Control) -> bool {
        match control {
            Control::Trigger => true,
            Control::SystemInfo | Control::Settings | Control::Close => {
                Control::header_actions(surface).contains(&control)
            }
            Control::Copy(id) | Control::Detail(id) | Control::Dismiss(id) => {
                surface == Surface::Status && self.details.contains_key(&id)
            }
        }
    }
    pub(crate) fn controls(&self, surface: Surface) -> impl Iterator<Item = Control> + '_ {
        let rows = if surface == Surface::Status {
            self.order.as_slice()
        } else {
            &[]
        };
        std::iter::once(Control::Trigger)
            .chain(Control::header_actions(surface).iter().copied())
            .chain(rows.iter().flat_map(|&id| Control::row(id)))
    }
    pub fn traverse(&self, reverse: bool) -> Control {
        let controls: Vec<_> = self.controls(Surface::Status).collect();
        let index = self
            .focus
            .and_then(|focused| controls.iter().position(|control| *control == focused))
            .unwrap_or(0);
        controls[(index + if reverse { controls.len() - 1 } else { 1 }) % controls.len()]
    }
    pub fn trigger<'a>(&'a self, notices: &'a NoticeStore, compact: bool) -> Element<'a, Message> {
        let alert = !notices.is_empty();
        let label: Element<'a, Message> = if compact {
            text(if alert {
                format!("! {}", notices.len())
            } else {
                "Status".into()
            })
            .size(13)
            .into()
        } else if alert {
            row![
                overlay::warning_icon(),
                text(format!("Status: {}", notices.len()))
            ]
            .spacing(8)
            .align_y(Center)
            .into()
        } else {
            row![
                text("Status:"),
                text("Ok").style(crate::fluent_theme::text_success)
            ]
            .spacing(5)
            .align_y(Center)
            .into()
        };
        overlay::control(
            Control::Trigger,
            container(label).center(Fill).into(),
            if compact {
                COMPACT_STATUS_WIDTH
            } else {
                STATUS_WIDTH
            },
            alert,
            self.environment,
        )
    }
    pub fn system_info(&self) -> Element<'_, Message> {
        overlay::control(
            Control::SystemInfo,
            container(text("System Info")).center(Fill).into(),
            INFO_WIDTH,
            false,
            self.environment,
        )
    }
    pub fn settings(&self) -> Element<'_, Message> {
        overlay::control(
            Control::Settings,
            container(text("Settings")).center(Fill).into(),
            SETTINGS_WIDTH,
            false,
            self.environment,
        )
    }
    pub(super) fn wrap<'a>(
        &'a self,
        content: Element<'a, crate::message::Message>,
        notices: &'a NoticeStore,
        surface: super::modal::Surface,
        fallback: Option<&'static str>,
    ) -> Element<'a, crate::message::Message> {
        overlay::host(content, self, notices, surface, fallback)
    }
    fn panel<'a>(&'a self, notices: &'a NoticeStore) -> Element<'a, Message> {
        let button = |control, label: &'static str, width| {
            overlay::control(
                control,
                container(text(label)).center(Fill).into(),
                width,
                false,
                self.environment,
            )
        };
        let rows = keyed_column(notices.rows().map(|notice| {
            let severity = text(notice.severity.label());
            let severity = match notice.severity {
                Severity::Warning => severity.style(crate::fluent_theme::text_warning),
                Severity::Error => severity.style(|theme: &Theme| iced::widget::text::Style {
                    color: Some(theme.tokens().status_danger_foreground1),
                }),
            };
            let source = text(source_label(notice.origin))
                .size(14)
                .style(crate::fluent_theme::text_secondary);
            let heading = row![text(notice.title).size(18), severity.size(14), source]
                .align_y(Center)
                .spacing(8)
                .wrap();
            let actions = row![
                button(Control::Copy(notice.id), notice.copy_state.label(), 106.0),
                button(Control::Dismiss(notice.id), "Dismiss", 78.0)
            ]
            .spacing(crate::fluent_theme::CONTROL_GAP)
            .wrap();
            let detail: Element<'a, Message> = if let Some(detail) = self.details.get(&notice.id) {
                let id = notice.id;
                iced::widget::text_editor(&detail.content)
                    .id(Control::Detail(id).id())
                    .size(14)
                    .padding(0)
                    .wrapping(iced::advanced::text::Wrapping::WordOrGlyph)
                    .on_action(move |action| Message::SelectDetail(id, action))
                    .key_binding(|press| {
                        use iced::widget::text_editor::Binding;
                        let binding = Binding::from_key_press(press)?;
                        matches!(
                            binding,
                            Binding::Copy
                                | Binding::Move(_)
                                | Binding::Select(_)
                                | Binding::SelectWord
                                | Binding::SelectLine
                                | Binding::SelectAll
                                | Binding::Unfocus
                        )
                        .then_some(binding)
                    })
                    .style(|theme: &Theme, _| iced::widget::text_editor::Style {
                        background: iced::Color::TRANSPARENT.into(),
                        border: iced::Border::default(),
                        placeholder: theme.tokens().neutral_foreground1,
                        value: theme.tokens().neutral_foreground1,
                        selection: theme.tokens().brand_background2,
                    })
                    .into()
            } else {
                text(&notice.detail)
                    .size(14)
                    .wrapping(iced::advanced::text::Wrapping::WordOrGlyph)
                    .into()
            };
            let header = super::shared::header_frame(
                container(
                    row![heading, actions]
                        .align_y(Center)
                        .spacing(12)
                        .wrap()
                        .vertical_spacing(8),
                )
                .padding([5, 9])
                .width(Fill),
                crate::fluent_theme::container_bordered_box,
            );
            let row = container(
                column![
                    header,
                    overlay::detail_text(notice.id, notice.presentation().clone(), detail)
                ]
                .spacing(8),
            )
            .id(format!("status.{}.notice", notice.id.0))
            .padding(crate::fluent_theme::CARD_PADDING)
            .width(Fill)
            .style(crate::fluent_theme::container_bordered_box);
            (notice.id.0, row.into())
        }))
        .spacing(8);
        container(
            column![
                row![
                    text(format!("Status ({})", notices.len()))
                        .size(20)
                        .font(crate::fluent_theme::HEADING_FONT),
                    space::horizontal(),
                    button(Control::Close, "Close", 64.0)
                ]
                .align_y(Center),
                scrollable(rows)
                    .id(SCROLL_ID)
                    .height(Length::Shrink)
                    .spacing(4)
                    .style(crate::fluent_theme::scrollable_default),
            ]
            .spacing(10),
        )
        .id(PANEL_ID)
        .padding(12)
        .width(Fill)
        .style(crate::fluent_theme::container_modal)
        .into()
    }
}
pub fn alert_style(theme: &Theme, pulse: f32, alert: bool) -> iced::widget::button::Style {
    let mut style =
        crate::fluent_theme::button_secondary(theme, iced::widget::button::Status::Active);
    style.border.width = if alert { 1.0 } else { 0.0 };
    if alert {
        style.border.color = iced::Color::WHITE;
        let base = match style.background {
            Some(iced::Background::Color(color)) => color,
            _ => iced::Color::TRANSPARENT,
        };
        style.background = Some(
            base.mix(iced::Color::from_rgb8(255, 151, 177), 0.18 + 0.14 * pulse)
                .into(),
        );
    }
    style
}

pub fn check_focus(
    controls: impl Iterator<Item = Control>,
    revision: u64,
) -> iced::Task<crate::message::Message> {
    struct Find {
        controls: Vec<(iced::advanced::widget::Id, Control)>,
        focused: Option<Control>,
    }
    impl iced::advanced::widget::Operation<Option<Control>> for Find {
        fn traverse(
            &mut self,
            operate: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<Option<Control>>),
        ) {
            operate(self);
        }
        fn focusable(
            &mut self,
            id: Option<&iced::advanced::widget::Id>,
            _: iced::Rectangle,
            state: &mut dyn iced::advanced::widget::operation::Focusable,
        ) {
            if state.is_focused() {
                self.focused = self
                    .controls
                    .iter()
                    .find(|(owned, _)| Some(owned) == id)
                    .map(|(_, control)| *control);
            }
        }
        fn finish(&self) -> iced::advanced::widget::operation::Outcome<Option<Control>> {
            iced::advanced::widget::operation::Outcome::Some(self.focused)
        }
    }
    iced::advanced::widget::operate(Find {
        controls: controls
            .map(|control| (control.id().into(), control))
            .collect(),
        focused: None,
    })
    .map(move |focused| {
        crate::message::Message::Status(Message::FocusChecked { revision, focused })
    })
}
