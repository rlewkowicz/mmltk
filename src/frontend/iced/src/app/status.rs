use super::*;
use crate::view::status::{Control, Message as StatusMessage};
impl App {
    /// Check whether a modal currently takes input away from the page.
    pub(super) fn modal_active(&self) -> bool {
        self.modal_surface() != crate::view::modal::Surface::Page
    }
    /// Resolve the active modal from application state and the settings editor.
    pub(super) fn modal_surface(&self) -> crate::view::modal::Surface {
        crate::view::modal::Surface::modal(&self.model, &self.settings)
    }
    /// Handle status controls, notice actions, clipboard results and focus restoration.
    pub(super) fn on_status(&mut self, message: StatusMessage) -> Task<Message> {
        crate::integration_control::status::interaction(
            &message,
            self.status.focus,
            self.status.open,
        );
        let foreground = self.status.foreground(
            displayed_model(&self.model, self.integration.as_ref()),
            &self.settings,
        );
        let notices = if let Some(integration) = self.integration.as_mut() {
            integration.status_notices(&mut self.model.notices)
        } else {
            &mut self.model.notices
        };
        let restore_after_close = self.status.open
            && matches!(
                &message,
                StatusMessage::Close
                    | StatusMessage::Outside
                    | StatusMessage::Hover(_)
                    | StatusMessage::Activate(
                        Control::Close | Control::Dismiss(_) | Control::Trigger,
                        _
                    )
            );
        let mut focus = None;
        match message {
            StatusMessage::Activate(Control::SystemInfo, _) => {
                if self
                    .status
                    .contains_control(foreground, Control::SystemInfo)
                {
                    self.status.close();
                    self.settings.open_info(true);
                    self.request_setup(crate::generated::SetupAction::Inspect);
                }
            }
            StatusMessage::Activate(Control::Settings, _) => {
                if self.status.contains_control(foreground, Control::Settings) {
                    self.status.close();
                    self.settings.open();
                }
            }
            StatusMessage::Activate(Control::Trigger, opening) => {
                self.status.activate(opening, !notices.is_empty());
                focus = Some(Control::Trigger);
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
                if !self.status.open {
                    return Task::none();
                }
                let (control, payload) = if matches!(message, StatusMessage::CopyDetail(_)) {
                    (Control::Detail(id), self.status.copy_detail(id))
                } else {
                    (
                        Control::Copy(id),
                        notices.get(id).map(|notice| notice.copy_text()),
                    )
                };
                if let Some(payload) = payload
                    && let Some(token) = notices.begin_copy(id)
                {
                    crate::view::status::environment::copy_feedback(notices, id);
                    self.status.focus = Some(control);
                    return Task::batch([
                        iced::widget::operation::focus(control.id()),
                        iced::clipboard::write(payload).map(move |result| {
                            Message::Status(StatusMessage::CopyResolved {
                                token: token.clone(),
                                result,
                            })
                        }),
                    ]);
                }
            }
            StatusMessage::Activate(Control::Dismiss(id), _) => {
                notices.dismiss(id);
                if notices.is_empty() {
                    self.status.close();
                }
            }
            StatusMessage::Activate(Control::Close, _)
            | StatusMessage::Close
            | StatusMessage::Outside => {
                self.status.close();
            }
            StatusMessage::Hover(inside) => {
                self.status.hover(inside, !notices.is_empty());
                if self.status.open
                    && matches!(
                        self.status.focus,
                        Some(Control::Settings | Control::SystemInfo)
                    )
                {
                    self.status.focus = None;
                }
            }
            StatusMessage::Focused(control, focused) => {
                if focused {
                    if self.status.contains_control(foreground, control) {
                        self.status.focus = Some(control);
                    }
                } else if self.status.focus == Some(control) {
                    return crate::view::status::check_focus(
                        self.status.controls(foreground),
                        self.interaction_revision,
                    );
                }
            }
            StatusMessage::FocusChecked { revision, focused } => {
                if revision != self.interaction_revision
                    || focused
                        .is_some_and(|control| !self.status.contains_control(foreground, control))
                {
                    return Task::none();
                }
                self.status.focus = focused;
                if focused.is_none() && self.status.open && !self.status.hover_opened() {
                    self.status.close();
                }
            }
            StatusMessage::Traverse(reverse) => {
                use crate::view::{modal, settings, shared::scroll::reveal_focused_in};
                if self.status.open {
                    focus = Some(self.status.traverse(reverse));
                } else {
                    let traverse = if foreground != modal::Surface::Page {
                        modal::traverse(reverse)
                    } else if reverse {
                        iced::widget::operation::focus_previous()
                    } else {
                        iced::widget::operation::focus_next()
                    };
                    return match (foreground, self.workspace.active()) {
                        (modal::Surface::FileDialog, _) => {
                            traverse.chain(reveal_focused_in(&[crate::view::file_dialog::LIST_ID]))
                        }
                        (modal::Surface::Settings, _) => {
                            let panes: &'static [&'static str] = if self.settings.info_open() {
                                &[crate::view::system_info::SCROLL_ID]
                            } else {
                                &[settings::PREFERENCES_SCROLL_ID]
                            };
                            traverse.chain(reveal_focused_in(panes))
                        }
                        (modal::Surface::Page, _) => traverse.chain(reveal_focused_in(&[
                            crate::view::NAVIGATION_SCROLL_ID,
                            crate::view::HORIZONTAL_SCROLL_ID,
                        ])),
                        _ => traverse,
                    };
                }
            }
            StatusMessage::CopyResolved { token, result } => {
                if !notices.finish_copy(token.clone(), result.is_ok()) {
                    return Task::none();
                }
                crate::view::status::environment::copy_feedback(notices, token.id);
                if let Some(integration) = self.integration.as_mut() {
                    return integration.status_copied(token, result.is_ok());
                }
            }
            #[cfg(target_arch = "wasm32")]
            StatusMessage::Environment(environment) => self.status.environment = environment,
        }
        if restore_after_close && !self.status.open {
            focus = (!self.status.hover_opened()).then_some(Control::Trigger);
            self.status.focus = focus;
        }
        if let Some(control) = focus {
            self.status.focus = Some(control);
            iced::widget::operation::focus(control.id())
        } else {
            Task::none()
        }
    }
}
