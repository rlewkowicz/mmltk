use super::*;
use crate::view::status::{Control, Message as StatusMessage, Opening};
impl App {
    pub(super) fn modal_active(&self) -> bool {
        self.settings.is_open()
            || self.settings.reset_confirmation()
            || self.model.dialog_context().is_some()
    }
    pub(super) fn on_status(&mut self, message: StatusMessage) -> Task<Message> {
        crate::integration_control::status::interaction(
            &message,
            self.status.focus,
            self.status.open,
        );
        let modal_active = self.modal_active();
        let notices = if let Some(integration) = self.integration.as_mut() {
            integration.status_notices(&mut self.model.notices)
        } else {
            &mut self.model.notices
        };
        let mut focus = None;
        match message {
            StatusMessage::Activate(Control::Settings, _) => {
                if !modal_active {
                    self.status.close();
                    self.settings.open();
                }
            }
            StatusMessage::Activate(Control::Trigger, opening) => {
                self.status.activate(opening, !notices.is_empty());
                if opening != Opening::Mouse {
                    focus = Some(Control::Trigger);
                }
            }
            StatusMessage::Activate(Control::Detail(id), _) => {
                if self.status.open && notices.get(id).is_some() {
                    focus = Some(Control::Detail(id));
                }
            }
            StatusMessage::SelectDetail(id, action) => {
                if self.status.open {
                    self.status.select_detail(id, action);
                }
            }
            StatusMessage::Activate(Control::Copy(id), _) | StatusMessage::CopyDetail(id) => {
                let detail_only = matches!(message, StatusMessage::CopyDetail(_));
                if let Some((token, mut payload)) = notices.begin_copy(id) {
                    let control = if detail_only {
                        let Some(detail) = self.status.copy_detail(id) else {
                            return Task::none();
                        };
                        payload = detail;
                        Control::Detail(id)
                    } else {
                        Control::Copy(id)
                    };
                    self.status.focus = Some(control);
                    return Task::batch([
                        iced::widget::operation::focus(control.id()),
                        iced::clipboard::write(payload).map(move |result| {
                            Message::Status(StatusMessage::CopyResolved { token, result })
                        }),
                    ]);
                }
            }
            StatusMessage::Activate(Control::Dismiss(id), _) => {
                notices.dismiss(id);
                if notices.is_empty() {
                    self.status.close();
                    focus = Some(Control::Trigger);
                }
            }
            StatusMessage::Activate(Control::Close, _) | StatusMessage::Close => {
                self.status.close();
                focus = Some(Control::Trigger);
            }
            StatusMessage::Outside => {
                self.status.close();
                if self.status.focus.is_some() {
                    focus = Some(Control::Trigger);
                }
            }
            StatusMessage::Hover(inside) => {
                let was_open = self.status.open;
                self.status.hover(inside, !notices.is_empty());
                if was_open
                    && !self.status.open
                    && self.status.focus.is_some_and(|control| {
                        !matches!(control, Control::Trigger | Control::Settings)
                    })
                {
                    focus = Some(Control::Trigger);
                }
            }
            StatusMessage::Focused(control, focused) => {
                if focused {
                    if self.status.contains_control(control) {
                        self.status.focus = Some(control);
                    }
                } else if self.status.focus == Some(control) {
                    return crate::view::status::check_focus(
                        self.status.controls(notices),
                        self.interaction_revision,
                    );
                }
            }
            StatusMessage::FocusChecked { revision, focused } => {
                if revision != self.interaction_revision
                    || focused.is_some_and(|control| !self.status.contains_control(control))
                {
                    return Task::none();
                }
                self.status.focus = focused;
                if focused.is_none() && self.status.open {
                    self.status.close();
                }
            }
            StatusMessage::Traverse(reverse) => {
                if self.status.open && self.status.focus.is_some() {
                    focus = Some(self.status.traverse(reverse, notices));
                } else {
                    return if reverse {
                        iced::widget::operation::focus_previous()
                    } else {
                        iced::widget::operation::focus_next()
                    };
                }
            }
            StatusMessage::CopyResolved { token, result } => {
                if !notices.finish_copy(token, result.is_ok()) {
                    return Task::none();
                }
                if let Some(integration) = self.integration.as_mut() {
                    return integration.status_copied(token, result.is_ok());
                }
            }
            #[cfg(target_arch = "wasm32")]
            StatusMessage::Environment(environment) => self.status.environment = environment,
        }
        if let Some(control) = focus {
            self.status.focus = Some(control);
            iced::widget::operation::focus(control.id())
        } else {
            Task::none()
        }
    }
}
