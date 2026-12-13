use super::settings_edit;
use crate::fluent_theme::Element;
use crate::generated::ExploreViewState;
use crate::presentation_surface::Surface;
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view::shared::controls::button;
use crate::view::shared::status_text;
use crate::view::shared::tooltip::responsive;
use crate::view_model::ApplicationModel;
use iced::widget::scrollable::{Direction, Scrollbar};
use iced::widget::{
    checkbox, column, container, progress_bar, row, scrollable, space, stack, text,
};
use iced::{Center, Fill, Length, Padding, Size};

const STATUS_HEIGHT: f32 = 30.0;

#[derive(Debug, Clone)]
pub enum Message {
    ViewOptions(bool),
    Overlay(super::overlay::Message),
    ScrollRequested(f32),
    ColumnsChanged(i32),
    RerollRequested,
    AugmentationToggled(bool),
    AugmentationRerollRequested,
    Scrolled {
        first_row: u32,
        row_fraction: f32,
        request: Option<crate::generated::ExploreViewportUpdate>,
    },
    Measured {
        size: Size,
        maximum_extent: crate::generated::VisualExtent,
        columns: u32,
    },
    Surface(super::state::GalleryInput),
}

#[derive(Debug, Clone)]
pub(super) enum Outcome {
    OverlayUpdated(crate::generated::ExploreOverlay),
    ScrollRequested(f32),
    SettingsEdited(EditSchedule),
    RerollRequested,
    AugmentationUpdated(crate::generated::ExploreAugmentationUpdate),
    AugmentationRerollRequested,
    ImageSelected(u32),
    LayoutMeasured,
    ViewportChanged(crate::generated::ExploreViewportUpdate),
}

pub(super) fn update(
    state: &mut super::state::State,
    snapshot: Option<&crate::generated::ExploreSnapshot>,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<Option<Outcome>, String> {
    Ok(Some(match message {
        Message::ViewOptions(open) => {
            state.gallery_options = Some(open);
            return Ok(None);
        }
        Message::ScrollRequested(offset) => {
            crate::integration_control::report_gallery_scroll("requested", || {
                [
                    f64::from(offset),
                    f64::from(state.gallery_first_row(0)),
                    f64::from(state.gallery_row_fraction()),
                    f64::from(snapshot.map_or(0, |value| value.viewport.firstrow)),
                ]
            });
            Outcome::ScrollRequested(offset)
        }
        Message::Overlay(message) => {
            Outcome::OverlayUpdated(super::overlay::update(state, snapshot, message)?)
        }
        Message::ColumnsChanged(columns) => {
            Outcome::SettingsEdited(settings_edit(settings, |draft| {
                crate::generated::edit_workflowsexploregridwidth(draft, columns)
            })?)
        }
        Message::RerollRequested => Outcome::RerollRequested,
        Message::AugmentationToggled(enabled) => {
            Outcome::AugmentationUpdated(crate::generated::ExploreAugmentationUpdate { enabled })
        }
        Message::AugmentationRerollRequested => Outcome::AugmentationRerollRequested,
        Message::Scrolled {
            first_row,
            row_fraction,
            request,
        } => {
            // The retained gallery scrollable remains laid out beneath detail
            // mode. Record its physical offset even while native viewport
            // mutation is unavailable so reopening cannot pair an old native
            // row with a different on-screen scroll position.
            state.record_gallery_scroll(first_row);
            state.record_gallery_fraction(row_fraction);
            if !snapshot.is_some_and(|value| {
                value.ready && value.mode == crate::generated::ExploreMode::Gallery
            }) {
                return Ok(None);
            }
            let Some(request) = request else {
                state.clear_viewport_admission();
                return Ok(None);
            };
            Outcome::ViewportChanged(request)
        }
        Message::Measured {
            size,
            maximum_extent,
            columns,
        } => {
            // The retained sensor also measures beneath Detail. Returning to
            // Gallery reconciles this geometry through the ordinary native event.
            // A first measurement also wakes an Open awaiting usable geometry.
            let changed = state.measure_gallery(size.width, size.height, maximum_extent, columns);
            if !changed {
                return Ok(None);
            }
            let Some(snapshot) =
                snapshot.filter(|value| value.mode == crate::generated::ExploreMode::Gallery)
            else {
                return Ok(Some(Outcome::LayoutMeasured));
            };
            let Some(request) = state.measured_layout_request(
                Some(snapshot),
                columns,
                snapshot.order.matchingcount,
            ) else {
                state.clear_viewport_admission();
                return Ok(Some(Outcome::LayoutMeasured));
            };
            Outcome::ViewportChanged(request)
        }
        Message::Surface(input) => {
            let snapshot = snapshot.filter(|value| {
                value.ready && value.mode == crate::generated::ExploreMode::Gallery
            });
            if snapshot.is_none() {
                return Ok(None);
            }
            match state.gallery_input(snapshot, input) {
                Some(super::state::GalleryGestureOutcome::Selected(index)) => {
                    Outcome::ImageSelected(index)
                }
                Some(super::state::GalleryGestureOutcome::Focused(_)) => return Ok(None),
                None => return Ok(None),
            }
        }
    }))
}

// Retained component focus suppresses same-cell motion before it becomes an
// application message. Selection and native viewport admission keep their owners.
fn local_gestures(
    state: &super::state::State,
    snapshot: Option<&crate::generated::ExploreSnapshot>,
    columns: u32,
) -> std::sync::Arc<
    dyn Fn(crate::presentation_surface::SurfaceGesture) -> Option<Message> + Send + Sync,
> {
    let hover = state.gallery_hover.clone();
    let current = super::state::GallerySource::current(snapshot);
    let focus_ready = snapshot.is_some_and(|snapshot| {
        state
            .measured_layout_request(Some(snapshot), columns, snapshot.order.matchingcount)
            .is_some()
    });
    std::sync::Arc::new(move |gesture| {
        let shown = crate::presentation_surface::gallery::displayed();
        hover
            .capture(
                current.as_ref(),
                shown
                    .as_ref()
                    .map(|(_, snapshot)| snapshot.metadata.as_ref()),
                gesture,
                focus_ready,
            )
            .map(Message::Surface)
    })
}

pub(super) fn view<'a>(
    state: &'a super::state::State,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    paired: Option<(
        Surface,
        std::sync::Arc<crate::presentation_surface::GalleryContent>,
    )>,
    width: f32,
    input: crate::workspace_input::Binding,
) -> Element<'a, Message> {
    let snapshot = model.explore.snapshot.as_ref();
    let presentation_title = model
        .explore
        .gallery_title(paired.is_some(), model.gallery_presentation());
    let columns = settings
        .draft
        .as_ref()
        .map_or(4, |draft| draft.workflows.explore.gallery_columns());
    let settings_available = settings.draft.is_some() && model.settings_edit_available();
    let mutation_available = !settings.has_local_edits() && model.explore_mutation_available();
    let augmentation_update_available = augmentation_toggle_available(model, settings);
    let shuffled = snapshot
        .is_some_and(|value| value.filter.order == crate::generated::ExploreOrder::Shuffled);
    let counts = snapshot.map_or_else(
        || "No dataset open".to_owned(),
        |value| {
            format!(
                "{} of {} samples",
                value.order.matchingcount, value.dataset.imagecount
            )
        },
    );
    let order = snapshot.map_or("Order unavailable", |value| match value.filter.order {
        crate::generated::ExploreOrder::Sequential => "Sequential order",
        crate::generated::ExploreOrder::Shuffled => "Shuffled order",
    });
    let page = |direction| {
        snapshot.and_then(|value| {
            mutation_available.then(|| page_message(state, value, columns, direction))
        })
    };
    let options_open = state.gallery_options.unwrap_or(width >= 620.0);
    let navigation = row![
        button("Earlier")
            .id("explore.gallery.earlier")
            .focusable()
            .on_press_maybe(page(PageDirection::Earlier)),
        button("Later")
            .id(super::GALLERY_LATER_ID)
            .focusable()
            .on_press_maybe(page(PageDirection::Later)),
    ]
    .push(shuffled.then(|| {
        button("Reshuffle")
            .id(super::RESHUFFLE_ID)
            .focusable()
            .on_press_maybe(mutation_available.then_some(Message::RerollRequested))
    }))
    .push(crate::view::shared::controls::disclosure_button(
        super::GALLERY_OPTIONS_ID,
        "View options",
        options_open,
        Message::ViewOptions(!options_open),
    ))
    .spacing(crate::fluent_theme::CONTROL_GAP)
    .wrap();
    let augmentation_enabled = snapshot.is_some_and(|value| value.augmentation.enabled);
    let seed = snapshot.map_or_else(
        || "Seed unavailable".to_owned(),
        |value| format!("Seed {}", value.augmentation.seed),
    );
    let augmentation = row![
        checkbox(augmentation_enabled)
            .focusable()
            .id(super::AUGMENTATION_TOGGLE_ID)
            .label("Augmentation preview")
            .on_toggle_maybe(augmentation_update_available.then_some(Message::AugmentationToggled)),
        button("Reroll augmentation")
            .focusable()
            .id(super::AUGMENTATION_REROLL_ID)
            .on_press_maybe(
                (mutation_available && augmentation_enabled)
                    .then_some(Message::AugmentationRerollRequested)
            ),
        container(status_text(seed).size(12).compact()).id(super::AUGMENTATION_SEED_ID),
    ]
    .align_y(Center)
    .spacing(crate::fluent_theme::CONTROL_GAP)
    .wrap();
    let overlay_controls = state.presented_filter(snapshot).map_or_else(
        || status_text("Overlays unavailable").into(),
        |request| {
            super::overlay::view(request.overlay, mutation_available, false).map(Message::Overlay)
        },
    );
    let options = column![
        row![text("Columns"), column_control(columns, settings_available)]
            .align_y(Center)
            .spacing(crate::fluent_theme::CONTROL_GAP),
        overlay_controls,
        augmentation,
    ]
    .spacing(crate::fluent_theme::CONTROL_GAP);
    let summary = row![
        crate::view::shared::tooltip::passive(
            text(counts.clone())
                .size(13)
                .font(crate::fluent_theme::HEADING_FONT),
            text(counts),
        ),
        status_text(order)
            .size(12)
            .compact()
            .style(crate::fluent_theme::text_secondary),
    ]
    .align_y(Center)
    .spacing(10)
    .wrap();
    let toolbar = crate::view::shared::card_header(
        column![
            summary,
            navigation,
            crate::view::shared::disclosure("explore.gallery.options", options_open, options),
        ]
        .spacing(crate::fluent_theme::FIELD_SPACING),
    );

    let empty_source = model
        .foreground_visual()
        .filter(|source| {
            matches!(
                source,
                crate::generated::PresentationSourceKind::Explore
                    | crate::generated::PresentationSourceKind::Upscale
            )
        })
        .unwrap_or(crate::generated::PresentationSourceKind::Explore);
    let input = input.for_source(empty_source, 0, None);
    let gallery = responsive(move |size| {
        gallery_viewport(
            state,
            snapshot,
            presentation_title,
            paired.clone(),
            size,
            columns,
            input.clone(),
            crate::workspace_fps::enabled(settings),
        )
    })
    .width(Fill)
    .height(Fill);
    let status = container(
        row![container(status_text(presentation_title).size(12)).width(Fill)]
            .push(model.explore.gallery_progress().map(readiness))
            .align_y(Center)
            .spacing(crate::fluent_theme::CONTROL_GAP),
    )
    .id(super::STATUS_CARD_ID)
    .padding(Padding::from([6, 10]))
    .width(Fill)
    .height(Length::Fixed(STATUS_HEIGHT))
    .style(crate::fluent_theme::container_header);
    container(column![toolbar, gallery, status].spacing(0))
        .width(Length::Fixed(width))
        .height(Fill)
        .style(crate::fluent_theme::container_card)
        .into()
}

fn augmentation_toggle_available(model: &ApplicationModel, settings: &SettingsModel) -> bool {
    !settings.has_local_edits() && model.explore_augmentation_update_available()
}

#[derive(Clone, Copy)]
enum PageDirection {
    Earlier,
    Later,
}

fn page_message(
    state: &super::state::State,
    snapshot: &crate::generated::ExploreSnapshot,
    columns: u32,
    direction: PageDirection,
) -> Message {
    let current = state.gallery_first_row(snapshot.viewport.firstrow);
    let first_row = match direction {
        PageDirection::Earlier => current.saturating_sub(1),
        PageDirection::Later => current.saturating_add(1),
    };
    Message::ScrollRequested(state.gallery_row_extent(columns) * first_row as f32)
}

fn gallery_viewport<'a>(
    state: &'a super::state::State,
    snapshot: Option<&'a crate::generated::ExploreSnapshot>,
    presentation_title: &'static str,
    displayed: Option<(
        Surface,
        std::sync::Arc<crate::presentation_surface::GalleryContent>,
    )>,
    size: Size,
    columns: u32,
    input: crate::workspace_input::Binding,
    show_fps: bool,
) -> Element<'a, Message> {
    let width = size.width.max(1.0);
    let height = size.height.max(1.0);
    let presented = displayed
        .as_ref()
        .map(|(_, snapshot)| snapshot.metadata.as_ref());
    // Missing pixels do not erase the logical document or the retained scroll row.
    let matching = presented.map_or_else(
        || snapshot.map_or(0, |value| value.order.matchingcount),
        |value| value.order.matchingcount,
    );
    let first_row = presented.map_or_else(
        || state.gallery_first_row(snapshot.map_or(0, |value| value.viewport.firstrow)),
        |value| value.viewport.firstrow,
    );
    let display_columns = presented.map_or(columns, |value| value.viewport.columns);
    let maximum_extent = snapshot.map_or(
        crate::generated::VisualExtent {
            width: 0,
            height: 0,
        },
        |value| value.maximumatlasextent.clone(),
    );
    let logical_geometry =
        super::state::logical_gallery_geometry(width, height, display_columns, matching, first_row);
    let presented_grid = presented.map_or((columns, logical_geometry.row_count()), |snapshot| {
        (snapshot.viewport.columns, snapshot.viewport.rowcount)
    });
    let virtual_height = logical_geometry.virtual_height();
    let surface: Element<'a, Message> = displayed.as_ref().map_or_else(
        || {
            let input_layer = crate::presentation_surface::labels::view(
                crate::presentation_surface::Program {
                    live_capture: None,
                    // The opaque empty-state panel covers this input layer.
                    show_fps: false,
                    input: Some(input.clone()),
                    local: None,
                    publish: None,
                    surface: Surface::empty(),
                    placement: crate::presentation_surface::Placement::Contain,
                    role: crate::presentation_surface::Role::Auxiliary,
                    control_id: super::GALLERY_WORKSPACE_ID,
                },
                crate::presentation_surface::labels::Source::Hidden,
                false,
            );
            stack![
                input_layer,
                container(
                    column![
                        space::vertical(),
                        text(presentation_title).size(22),
                        space::vertical()
                    ]
                    .align_x(Center)
                )
                .id(super::GALLERY_EMPTY_ID)
                .center(Fill)
                .width(Fill)
                .height(Fill)
                .style(crate::fluent_theme::container_workspace)
            ]
            .into()
        },
        |(surface, metadata)| {
            let empty = metadata.is_empty();
            let image = crate::presentation_surface::labels::view(
                crate::presentation_surface::Program {
                    show_fps: show_fps && !empty,
                    live_capture: None,
                    input: Some(input.for_source(
                        crate::generated::PresentationSourceKind::Explore,
                        0,
                        None,
                    )),
                    local: Some(local_gestures(state, snapshot, columns)),
                    surface: *surface,
                    publish: None,
                    placement: crate::presentation_surface::Placement::GalleryGrid {
                        first_row,
                        columns: presented_grid.0,
                        rows: presented_grid.1,
                        row_capacity: presented.map_or(presented_grid.1, |snapshot| {
                            snapshot.gallery.layout.rowcapacity
                        }),
                        row_origin: presented
                            .map_or(0, |snapshot| snapshot.gallery.layout.roworigin),
                    },
                    role: crate::presentation_surface::Role::Auxiliary,
                    control_id: super::GALLERY_WORKSPACE_ID,
                },
                crate::presentation_surface::labels::Source::Gallery(
                    metadata.clone(),
                    state
                        .presented_filter(snapshot)
                        .map_or(metadata.metadata.overlay.showlabels, |request| {
                            request.overlay.showlabels
                        }),
                ),
                snapshot.is_some_and(|s| s.busy || s.renderpending),
            );
            if empty {
                stack![
                    image,
                    container(text("No samples match the filters").size(22))
                        .id(super::GALLERY_EMPTY_ID)
                        .center(Fill)
                        .width(Fill)
                        .height(Fill)
                        .style(crate::fluent_theme::container_workspace)
                ]
                .into()
            } else {
                image
            }
        },
    );
    // The scrollable owns the transform of images, labels, and hit testing.
    // Only the native window is materialized; spacers retain the full row-based extent.
    let row_side = width / presented_grid.0.max(1) as f32;
    let top = first_row as f32 * row_side;
    let atlas_height = if matching == 0 {
        height
    } else {
        presented_grid.1 as f32 * row_side
    };
    let content = column![
        space::vertical().height(Length::Fixed(top)),
        container(surface)
            .width(Fill)
            .height(Length::Fixed(atlas_height)),
        space::vertical().height(Length::Fixed(
            (virtual_height - top - atlas_height).max(0.0)
        )),
    ]
    .spacing(0);
    let scroll_capacity = maximum_extent.clone();
    let scroll_layer = scrollable(content)
        .id(super::GALLERY_WORKSPACE_ID)
        .direction(Direction::Vertical(
            Scrollbar::new().width(5).scroller_width(5),
        ))
        .style(crate::fluent_theme::scrollable_default)
        .on_scroll(move |viewport| {
            let offset = viewport.absolute_offset().y;
            let first_row = logical_geometry.first_row_for_offset(offset);
            let row_fraction = (offset / logical_geometry.row_extent()).fract();
            crate::integration_control::report_gallery_scroll("observed", || {
                [
                    f64::from(offset),
                    f64::from(logical_geometry.row_extent()),
                    f64::from(first_row),
                    f64::from(matching),
                ]
            });
            let request = super::state::gallery_geometry_at_fraction(
                width,
                height,
                scroll_capacity.clone(),
                columns,
                matching,
                first_row,
                row_fraction,
            )
            .map(|geometry| crate::generated::ExploreViewportUpdate {
                viewport: geometry.viewport().clone(),
            });
            Message::Scrolled {
                first_row,
                row_fraction,
                request,
            }
        })
        .width(Fill)
        .height(Fill);
    let requested = super::state::gallery_geometry_at_fraction(
        width,
        height,
        maximum_extent.clone(),
        columns,
        matching,
        state.gallery_first_row(first_row),
        state.gallery_row_fraction(),
    );
    let outcome = snapshot
        .and_then(|snapshot| snapshot.viewportresult.as_ref())
        .filter(|result| {
            requested
                .as_ref()
                .is_some_and(|geometry| geometry.viewport() == &result.request.viewport)
        })
        .map_or(crate::generated::ExploreViewportOutcome::Ready, |result| {
            result.outcome
        });
    let capacity_copy = match outcome {
        crate::generated::ExploreViewportOutcome::Ready => None,
        crate::generated::ExploreViewportOutcome::VisibleCapacityExceeded => Some(format!(
            "This viewport exceeds the {}-tile capacity. Reduce columns or viewport height.",
            crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY
        )),
        crate::generated::ExploreViewportOutcome::AtlasExtentExceeded => Some(
            "This viewport exceeds the native atlas dimensions. Reduce columns or viewport height."
                .to_owned(),
        ),
    };
    let capacity_notice: Element<'a, Message> = capacity_copy.map_or_else(
        || space::horizontal().width(0).into(),
        |copy| {
            container(status_text(copy).align_x(Center))
                .id(super::GALLERY_CAPACITY_ID)
                .center(Fill)
                .width(Fill)
                .height(Fill)
                .style(crate::fluent_theme::container_workspace)
                .into()
        },
    );
    let show_capacity = maximum_extent.clone();
    iced::widget::sensor(stack![scroll_layer, capacity_notice])
        .key((
            snapshot.map_or(0, |snapshot| snapshot.dataset.identity),
            columns,
            maximum_extent.width,
            maximum_extent.height,
        ))
        .on_show(move |size| Message::Measured {
            size,
            maximum_extent: show_capacity.clone(),
            columns,
        })
        .on_resize(move |size| Message::Measured {
            size,
            maximum_extent: maximum_extent.clone(),
            columns,
        })
        .into()
}

fn readiness((ready, total): (usize, usize)) -> Element<'static, Message> {
    const BAR_WIDTH: f32 = 48.0;
    let caption = container(
        status_text(format!("{ready}/{total} ready"))
            .size(12)
            .compact(),
    )
    .id("explore.gallery.ready");
    let bar = progress_bar(0.0..=total.max(1) as f32, ready as f32)
        .length(BAR_WIDTH)
        .girth(5);
    stack![
        container(caption).padding(Padding::ZERO.right(BAR_WIDTH + 5.0)),
        container(bar).align_right(Fill).center_y(Fill),
    ]
    .width(Length::Shrink)
    .into()
}

fn column_control(columns: u32, available: bool) -> Element<'static, Message> {
    if available {
        let value = columns as i32;
        iced_aw::number_input(
            &value,
            ExploreViewState::gallery_column_range(),
            Message::ColumnsChanged,
        )
        .ignore_scroll(true)
        .ignore_buttons(true)
        .width(Length::Fixed(42.0))
        .into()
    } else {
        text(columns).into()
    }
}

#[cfg(test)]
mod tests {
    use super::super::state;
    use super::*;
    use crate::view_model::test_support::explore_snapshot;

    #[test]
    fn gallery_navigation_and_options_wrap_with_their_control_ids() {
        use crate::view::explore;
        use crate::view::shared::scroll::FindControl;
        use iced::advanced::widget::Operation;
        use iced::advanced::{renderer::Headless, widget};
        use iced_runtime::{UserInterface, user_interface::Cache};

        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .unwrap();
        let mut model = crate::view_model::test_support::bootstrapped();
        let snapshot = model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.dataset.imagecount = 2;
        snapshot.order.matchingcount = 2;
        snapshot.filter.order = crate::generated::ExploreOrder::Shuffled;
        snapshot.augmentation.enabled = true;
        snapshot.augmentation.seed = u64::MAX;
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.gallery.slots = vec![true, false];
        snapshot.order.visibleindices = vec![0, 1];
        let mut settings = crate::view::settings::installed_settings_model();
        let mut state = state::State::default();
        let mut cache = Cache::new();

        for (width, choice, options_open, generation) in [
            (619.0, None, false, 1),
            (620.0, None, true, 1),
            (210.0, Some(true), true, 1),
            (900.0, None, true, 1),
            (210.0, Some(false), false, 1),
            (900.0, None, false, 0),
        ] {
            if let Some(open) = choice {
                assert!(
                    update(
                        &mut state,
                        model.explore.snapshot.as_ref(),
                        &mut settings,
                        Message::ViewOptions(open),
                    )
                    .unwrap()
                    .is_none()
                );
            }
            model.explore.snapshot.as_mut().unwrap().gallery.generation = generation;
            let size = Size::new(width, 900.0);
            let gallery = view(&state, &model, &settings, None, width, Default::default());
            let mut ui = UserInterface::build(gallery, size, cache, &mut renderer);
            let mut bounds = |id: &'static str| {
                let mut find = FindControl::new(id.into());
                ui.operate(&renderer, &mut widget::operation::black_box(&mut find));
                let widget::operation::Outcome::Some(found) = find.finish() else {
                    panic!("incomplete measurement for {id}")
                };
                found.map(|control| {
                    assert!(
                        control.target.width > 0.0 && control.target.height > 0.0,
                        "{id}"
                    );
                    assert!(
                        control.target.is_within(&iced::Rectangle::with_size(size)),
                        "{id}"
                    );
                    control.target
                })
            };
            let [earlier, later, shuffle, options] = [
                "explore.gallery.earlier",
                explore::GALLERY_LATER_ID,
                explore::RESHUFFLE_ID,
                explore::GALLERY_OPTIONS_ID,
            ]
            .map(|id| bounds(id).unwrap());
            assert!(later.y >= earlier.y && shuffle.y >= later.y);
            assert_eq!(options.y > earlier.y, width == 210.0);
            let [toggle, reroll, seed] = [
                explore::AUGMENTATION_TOGGLE_ID,
                explore::AUGMENTATION_REROLL_ID,
                explore::AUGMENTATION_SEED_ID,
            ]
            .map(&mut bounds);
            assert_eq!(
                [toggle.is_some(), reroll.is_some(), seed.is_some()],
                [options_open; 3]
            );
            if options_open {
                let (toggle, reroll, seed) = (toggle.unwrap(), reroll.unwrap(), seed.unwrap());
                assert!(reroll.center_y() >= toggle.center_y());
                assert_eq!(seed.center_y() > toggle.center_y() + 1.0, width == 210.0);
            }
            let status = bounds(explore::STATUS_CARD_ID).unwrap();
            assert_eq!(status.height, STATUS_HEIGHT);
            assert_eq!(status.width, width);
            let caption = bounds("explore.gallery.ready");
            assert_eq!(caption.is_some(), generation > 0);
            if let Some(caption) = caption {
                assert!(caption.is_within(&status));
            }
            cache = ui.into_cache();
        }
    }

    #[test]
    fn readiness_reserves_the_bar_and_reuses_the_settled_caption() {
        use iced::advanced::renderer::{Headless, Renderer as _};
        use iced::advanced::{layout, text, widget};
        type Paragraph = <iced::Renderer as text::Renderer>::Paragraph;
        fn caption(tree: &widget::Tree) -> &Paragraph {
            // The stack's base holds the tooltip, its StatusText and the live Text.
            tree.children[0].children[0].children[0]
                .state
                .downcast_ref::<widget::text::State<Paragraph>>()
                .raw()
        }
        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .unwrap();
        let mut element = readiness((0, 0));
        let mut tree = widget::Tree::new(&element);
        for (counts, width, scale) in [
            ((123456, 234567), 400.0_f32, 1.0),
            ((123456, 234567), 90.0, 1.0),
            ((123456, 234567), 53.0, 1.0),
            ((123456, 234567), 30.0, 1.0),
            ((123456, 234567), 0.0, 1.0),
            ((1, 2), 90.0, 1.0),
            ((1, 2), 90.0, 2.0),
            ((0, 0), 400.0, 2.0),
        ] {
            renderer.hint(scale);
            element = readiness(counts);
            tree.diff(&mut element);
            let limits = layout::Limits::new(Size::ZERO, Size::new(width, 100.0));
            let node = element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            let label = node.children()[0].children()[0].bounds();
            let bar = node.children()[1].children()[0].bounds();
            assert_eq!(bar.size(), Size::new(width.min(48.0), 5.0));
            assert!((bar.center_y() - label.center_y()).abs() < 0.01);
            assert!((bar.x + bar.width - node.size().width).abs() < 0.01);
            let gap = width.min(53.0) - width.min(48.0);
            assert!((bar.x - label.width - gap).abs() < 0.01);
            assert!(node.size().width <= width);
            if width == 400.0 {
                assert!(node.size().width < width);
            }
            let settled = caption(&tree).clone();
            assert_eq!(
                settled.buffer().lines[0].text(),
                format!("{}/{} ready", counts.0, counts.1)
            );
            for rebuild in [false, true] {
                if rebuild {
                    element = readiness(counts);
                    tree.diff(&mut element);
                }
                let same = element
                    .as_widget_mut()
                    .layout(&mut tree, &renderer, &limits);
                assert_eq!(same.size(), node.size());
                assert!(std::ptr::eq(settled.buffer(), caption(&tree).buffer()));
            }
        }
    }

    #[test]
    fn native_viewport_tracks_real_scroll_and_stays_within_capacity() {
        let capacity = crate::generated::VisualExtent {
            width: 600,
            height: 420,
        };
        let geometry =
            state::gallery_geometry(600.0, 420.0, capacity.clone(), 4, 1_000, 200).unwrap();
        let viewport = geometry.viewport();
        assert_eq!(viewport.firstrow, 200);
        assert!(
            viewport.rowcount * viewport.columns <= crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY
        );
        let end = state::gallery_geometry(600.0, 420.0, capacity, 4, 1_000, u32::MAX).unwrap();
        assert_eq!(end.viewport().firstrow, 249);
    }

    #[test]
    fn unknown_native_extent_keeps_logical_scroll_and_recovers_exact_grid() {
        let logical = state::logical_gallery_geometry(600.0, 420.0, 4, 1_000, 0);
        let first_row = logical.first_row_for_offset(1_200.0);
        assert!(
            state::gallery_geometry(
                600.0,
                420.0,
                crate::generated::VisualExtent {
                    width: 0,
                    height: 0,
                },
                4,
                1_000,
                first_row,
            )
            .is_none()
        );
        let recovered = state::gallery_geometry(
            600.0,
            420.0,
            crate::generated::VisualExtent {
                width: 600,
                height: 420,
            },
            4,
            1_000,
            first_row,
        )
        .unwrap();
        assert_eq!(recovered.viewport().firstrow, first_row);
        assert_eq!(recovered.viewport().extent.width % 4, 0);
    }

    #[test]
    fn unknown_native_extent_pager_retains_row_without_reusing_stale_viewport() {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.order.matchingcount = 1_000;
        snapshot.viewport.firstrow = 4;
        let mut state = state::State::default();
        assert!(state.measure_gallery(
            600.0,
            420.0,
            crate::generated::VisualExtent {
                width: 0,
                height: 0,
            },
            4,
        ));

        let Message::ScrollRequested(offset) =
            page_message(&state, &snapshot, 4, PageDirection::Later)
        else {
            panic!("pager must use the deferred scroll path");
        };
        assert_eq!(offset, 750.0);
        state.record_gallery_scroll(5);

        assert!(state.measure_gallery(
            600.0,
            420.0,
            crate::generated::VisualExtent {
                width: 600,
                height: 420,
            },
            4,
        ));
        let recovered = state
            .measured_layout_request(Some(&snapshot), 4, 1_000)
            .unwrap();
        assert_eq!(recovered.viewport.firstrow, 5);
        assert_eq!(recovered.viewport.extent.width % 4, 0);
    }

    #[test]
    fn retained_gallery_records_physical_scroll_while_detail_is_active() {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.mode = crate::generated::ExploreMode::Detail;
        snapshot.order.matchingcount = 127;
        snapshot.viewport.firstrow = 33;
        let mut state = state::State::default();
        assert!(state.measure_gallery(
            900.0,
            900.0,
            crate::generated::VisualExtent {
                width: 1920,
                height: 1080,
            },
            3,
        ));
        state.record_gallery_scroll(33);

        assert!(
            update(
                &mut state,
                Some(&snapshot),
                &mut SettingsModel::default(),
                Message::Scrolled {
                    first_row: 0,
                    row_fraction: 0.0,
                    request: None,
                },
            )
            .unwrap()
            .is_none()
        );

        let reopened = state
            .measured_layout_request(Some(&snapshot), 3, snapshot.order.matchingcount)
            .unwrap();
        assert_eq!(reopened.viewport.firstrow, 0);
    }

    #[test]
    fn measurements_retain_capacity_without_native_state_and_deduplicate_when_available() {
        let mut state = state::State::default();
        let mut settings = SettingsModel::default();
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.order.matchingcount = 127;
        let measurement = |height| Message::Measured {
            size: Size::new(601.5, 420.25),
            maximum_extent: crate::generated::VisualExtent {
                width: 1024,
                height,
            },
            columns: 4,
        };
        assert!(matches!(
            update(&mut state, None, &mut settings, measurement(0)).unwrap(),
            Some(Outcome::LayoutMeasured)
        ));
        assert_eq!(state.gallery_size(), Some(Size::new(601.5, 420.25)));
        assert!(
            state
                .measured_layout_request(Some(&snapshot), 4, 127)
                .is_none()
        );
        assert!(matches!(
            update(
                &mut state,
                Some(&snapshot),
                &mut settings,
                measurement(1024)
            )
            .unwrap(),
            Some(Outcome::ViewportChanged(_))
        ));
        assert!(
            update(
                &mut state,
                Some(&snapshot),
                &mut settings,
                measurement(1024)
            )
            .unwrap()
            .is_none()
        );
    }

    #[test]
    fn focus_requires_an_exact_grid_and_a_displayed_image() {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.order.matchingcount = 8;
        snapshot.order.visibleindices = (0..8).collect();
        snapshot.viewport.columns = 4;
        snapshot.viewport.rowcount = 2;
        snapshot.viewport.extent = crate::generated::VisualExtent {
            width: 400,
            height: 200,
        };
        snapshot.gallery.slots = vec![true; snapshot.order.visibleindices.len()];
        crate::view_model::test_support::gallery_layout(&mut snapshot);
        crate::presentation_surface::reset_test_releases();
        crate::view_model::test_support::offer_explore(
            &crate::view_model::test_support::gallery_image(&snapshot),
            1,
        );
        let mut state = state::State::default();
        assert!(state.measure_gallery(
            400.0,
            200.0,
            crate::generated::VisualExtent {
                width: 0,
                height: 0,
            },
            4,
        ));
        let gesture = crate::presentation_surface::SurfaceGesture {
            kind: crate::presentation_surface::SurfaceGestureKind::Viewport,
            sample: crate::presentation_surface::SurfaceSample {
                width: 400,
                height: 200,
                x: 50,
                y: 50,
                content_x: 50.0,
                content_y: 50.0,
                pressed: false,
            },
        };

        assert!(local_gestures(&state, Some(&snapshot), 4)(gesture).is_none());

        assert!(state.measure_gallery(
            400.0,
            200.0,
            crate::generated::VisualExtent {
                width: 400,
                height: 200,
            },
            4,
        ));
        assert!(
            local_gestures(&state, Some(&snapshot), 4)(gesture).is_none(),
            "viewport gestures without displayed pixels must preserve focus"
        );
    }

    #[test]
    fn augmentation_toggle_and_both_rerolls_encode_distinct_endpoints() {
        let mut state = state::State::default();
        let mut settings = SettingsModel::default();
        assert!(matches!(
            update(
                &mut state,
                None,
                &mut settings,
                Message::AugmentationToggled(true),
            )
            .unwrap(),
            Some(Outcome::AugmentationUpdated(
                crate::generated::ExploreAugmentationUpdate { enabled: true }
            ))
        ));

        let toggle = crate::generated::encode_explore_UpdateAugmentation(
            1,
            crate::generated::ExploreAugmentationUpdate { enabled: true },
        );
        let augmentation = crate::generated::encode_explore_RerollAugmentation(2);
        let order = crate::generated::encode_explore_Reroll(3);
        assert_eq!(
            toggle.endpoint,
            crate::generated::ApplicationIntentEndpoint::ExploreUpdateAugmentation
        );
        assert_eq!(
            augmentation.endpoint,
            crate::generated::ApplicationIntentEndpoint::ExploreRerollAugmentation
        );
        assert_eq!(
            order.endpoint,
            crate::generated::ApplicationIntentEndpoint::ExploreReroll
        );
        assert_ne!(augmentation.record.endpoint_id, order.record.endpoint_id);
        assert_eq!(toggle.record.fields.len(), 1);
    }

    #[test]
    fn no_dataset_toggle_accepts_latest_input_while_its_intent_is_pending() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let settings = crate::view::settings::installed_settings_model();
        let snapshot = model.explore.snapshot.as_ref().unwrap();
        assert!(!snapshot.ready);
        assert!(augmentation_toggle_available(&model, &settings));
        assert!(!model.explore_mutation_available());

        let pending = model
            .begin_intent(crate::generated::ApplicationIntentEndpoint::ExploreUpdateAugmentation)
            .unwrap();
        assert!(augmentation_toggle_available(&model, &settings));
        model.abandon_intent(pending);
        assert!(augmentation_toggle_available(&model, &settings));
    }
}
