use super::settings_edit;
use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::studio::gallery_toolbar::{self as site, Action};
use crate::studio::layout::{Number, number};
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view::shared::tooltip::responsive;
use crate::view_model::ApplicationModel;
use iced::widget::scrollable;
use iced::widget::scrollable::{Direction, Scrollbar};
use iced::{Fill, Size};

#[cfg(test)]
const STATUS_HEIGHT: f32 = 44.0;

/// Offer one through ten columns without restricting saved widths or native admission.
const COLUMN_CHOICES: &[i32] = &[1, 2, 3, 4, 5, 6, 7, 8, 9, 10];

/// Toolbar facts for paging, layout, overlays and augmentation.
pub(crate) struct ExploreGalleryTools {
    /// The installed dataset is ready to browse.
    pub(crate) open: bool,
    /// Number of samples meeting the active criteria.
    pub(crate) matching: u32,
    /// Number of images in the installed dataset.
    pub(crate) total: u32,
    /// Installed traversal policy when a snapshot exists.
    pub(crate) order: Option<crate::generated::ExploreOrder>,
    /// Allow requesting a preceding row when mutations are available.
    pub(crate) earlier: bool,
    /// Allow requesting a following row when mutations are available.
    pub(crate) later: bool,
    /// Permit changing the current randomized order.
    pub(crate) reshuffle: bool,
    /// The active ordering policy uses a shuffle seed.
    pub(crate) shuffled: bool,
    /// Explicit options visibility or the width-dependent default.
    pub(crate) expanded: bool,
    /// Studio reserves positive height for the featured image strip.
    pub(crate) can_feature: bool,
    /// The viewport uses a featured image and pinned strip.
    pub(crate) featured: bool,
    /// Displayed column count from draft settings or native defaults.
    pub(crate) columns: Option<i32>,
    /// Settings admission permits changing the column count.
    pub(crate) editable: bool,
    /// Visibility controls can be built from current overlay facts.
    pub(crate) overlays: bool,
    /// Training augmentation previews are enabled in the snapshot.
    pub(crate) augmented: bool,
    /// Settled settings permit an augmentation change.
    pub(crate) can_augment: bool,
    /// A new variation can be requested for enabled augmentation.
    pub(crate) reroll: bool,
    /// Current preview seed when a snapshot exists.
    pub(crate) seed: Option<u64>,
}

impl crate::studio::Page for ExploreGalleryTools {
    /// Associate the gallery toolbar with the Explore workspace.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Explore;
}

/// Input from gallery controls, layout measurements or the presented surface.
#[derive(Debug, Clone)]
pub enum Message {
    /// Override automatic disclosure of gallery options.
    ViewOptions(
        /// Requested visibility retained across subsequent resizes.
        bool,
    ),
    /// Switch between grid and featured image layouts.
    ContactSheet(
        /// Use the contact sheet when true.
        bool,
    ),
    /// Toggle a shared annotation visibility setting.
    Overlay(
        /// Layer change applied against the current presented filter.
        super::overlay::Message,
    ),
    /// Request repositioning of the gallery scrollable.
    ScrollRequested(
        /// Absolute vertical scroll position in logical pixels.
        f32,
    ),
    /// Edit the number of cards per row.
    ColumnsChanged(
        /// New grid width passed to the generated settings editor.
        i32,
    ),
    /// Request a different shuffled traversal.
    RerollRequested,
    /// Enable or disable augmented training examples.
    AugmentationToggled(
        /// Preview state to send to Explore.
        bool,
    ),
    /// Request new augmentation randomness without reshuffling samples.
    AugmentationRerollRequested,
    /// Record physical scrolling even underneath the detail viewer.
    Scrolled {
        /// Zero-based logical row at the top of the viewport.
        first_row: u32,
        /// Fraction of the leading row scrolled away, zero in strip mode.
        row_fraction: f32,
        /// Optional native geometry computed for this scroll position.
        request: Option<crate::generated::ExploreViewportUpdate>,
    },
    /// Observe a new gallery layout or atlas capacity.
    Measured {
        /// Measured logical dimensions of the gallery.
        size: Size,
        /// Maximum reported native atlas dimensions in pixels.
        maximum_extent: crate::generated::VisualExtent,
        /// Number of columns used for this measurement.
        columns: u32,
    },
    /// Handle a sampled gesture from the gallery surface.
    Surface(
        /// Hit retained with the original surface and component identity.
        super::state::GalleryInput,
    ),
}

/// Application action produced after local gallery processing.
#[derive(Debug, Clone)]
pub(super) enum Outcome {
    /// Publish a revised overlay configuration.
    OverlayUpdated(
        /// Layer choices including the latest pending edits.
        crate::generated::ExploreOverlay,
    ),
    /// Move the retained scrollable to an absolute position.
    ScrollRequested(
        /// Top offset in logical pixels for the scroll operation.
        f32,
    ),
    /// Schedule persistence of an edited column count.
    SettingsEdited(
        /// Submission cadence for the pending grid width change.
        EditSchedule,
    ),
    /// Generate a fresh shuffle seed for sample traversal.
    RerollRequested,
    /// Apply a change to augmentation preview availability.
    AugmentationUpdated(
        /// Native update carrying the chosen enabled state.
        crate::generated::ExploreAugmentationUpdate,
    ),
    /// Recompute augmented examples with fresh randomness.
    AugmentationRerollRequested,
    /// Open the image at a newly pressed gallery cell.
    ImageSelected(
        /// Compiled index resolved from the displayed slot.
        u32,
    ),
    /// Reconsider pending opens or layout after geometry changes.
    LayoutMeasured,
    /// Request the atlas covering the latest visible rows.
    ViewportChanged(
        /// Native viewport paired with the latest retained scroll state.
        crate::generated::ExploreViewportUpdate,
    ),
}

/// Retain measurements and scrolling under detail, forwarding eligible gallery requests and
/// reporting edit errors.
pub(super) fn update(
    state: &mut super::state::State,
    snapshot: Option<&crate::generated::ExploreSnapshot>,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<Option<Outcome>, String> {
    Ok(Some(match message {
        Message::ContactSheet(value) => {
            state.contact_sheet = value;
            state.record_gallery_fraction(0.0);
            let Some(snapshot) = snapshot.filter(|value| value.ready) else {
                return Ok(None);
            };
            let row = state.gallery_first_row(snapshot.viewport.firstrow);
            Outcome::ScrollRequested(
                state.gallery_row_extent(snapshot.viewport.columns) * row as f32,
            )
        }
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

/// Capture gestures against displayed metadata and suppress repeated hover over the same cell.
/// Retained focus filters motion before application dispatch.
fn local_gestures(
    state: &super::state::State,
    snapshot: Option<&crate::generated::ExploreSnapshot>,
    columns: u32,
) -> std::sync::Arc<
    dyn Fn(crate::presentation_surface::SurfaceGesture) -> Option<Message> + Send + Sync,
> {
    let hover = state.gallery_hover.clone();
    let current = super::state::current_gallery(snapshot);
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

/// Render the gallery toolbar and measured surface using paired image metadata when available.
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
    let columns = settings.draft.as_ref().map_or_else(
        || {
            crate::generated::default_workflowsexploregridwidth().expect("native gallery default")
                as u32
        },
        |draft| draft.workflows.explore.gallery_columns(),
    );
    let available = !settings.has_local_edits() && model.explore_mutation_available();
    let overlays = state
        .presented_filter(snapshot)
        .map(|request| super::overlay::view(request.overlay, available, false));
    let order = snapshot.map(|value| value.filter.order);
    let augmented = snapshot.is_some_and(|value| value.augmentation.enabled);
    let tools = ExploreGalleryTools {
        open: snapshot.is_some_and(|snapshot| snapshot.ready),
        matching: snapshot.map_or(0, |value| value.order.matchingcount),
        total: snapshot.map_or(0, |value| value.dataset.imagecount),
        order,
        earlier: available && snapshot.is_some(),
        later: available && snapshot.is_some(),
        reshuffle: available,
        shuffled: order == Some(crate::generated::ExploreOrder::Shuffled),
        can_feature: number(Number::StripHeight) > 0.0,
        featured: state.strip_visible(),
        expanded: state
            .gallery_options
            .unwrap_or(width >= crate::studio::EXPLORE_OPTIONS),
        columns: Some(columns as i32),
        editable: settings.draft.is_some() && model.settings_edit_available(),
        overlays: overlays.is_some(),
        augmented,
        can_augment: augmentation_toggle_available(model, settings),
        reroll: available && augmented,
        seed: snapshot.map(|value| value.augmentation.seed),
    };
    let toolbar =
        site::view(&site::State::default(), &tools, COLUMN_CHOICES, overlays).map(move |action| {
            match action {
                Action::GalleryEarlier => page_message(
                    state,
                    snapshot.expect("enabled pager"),
                    columns,
                    PageDirection::Earlier,
                ),
                Action::GalleryLater => page_message(
                    state,
                    snapshot.expect("enabled pager"),
                    columns,
                    PageDirection::Later,
                ),
                Action::GalleryReshuffle => Message::RerollRequested,
                Action::GalleryGrid(grid) => Message::ContactSheet(grid),
                Action::GalleryOptions(open) => Message::ViewOptions(open),
                Action::GalleryColumns(value) => Message::ColumnsChanged(value),
                Action::GalleryOverlay(message) => Message::Overlay(message),
                Action::GalleryAugment(value) => Message::AugmentationToggled(value),
                Action::GalleryReroll => Message::AugmentationRerollRequested,
            }
        });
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
    crate::studio::explore_gallery::view(
        width,
        presentation_title.into(),
        toolbar,
        gallery.into(),
        model.explore.gallery_progress().map(readiness),
    )
}

/// Require settled local settings and native permission to change augmentation.
fn augmentation_toggle_available(model: &ApplicationModel, settings: &SettingsModel) -> bool {
    !settings.has_local_edits() && model.explore_augmentation_update_available()
}

/// Direction for a single logical row step.
#[derive(Clone, Copy)]
enum PageDirection {
    /// Move one row toward the dataset start.
    Earlier,
    /// Move one row toward the dataset end.
    Later,
}

/// Convert a saturating row step into a logical scroll offset.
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

/// Measure one card row for a strip and enforce at least one logical pixel of height.
fn measured_rows(mut size: Size, strip: bool, columns: u32) -> Size {
    if strip {
        size.height = (size.width / columns.max(1) as f32).floor();
    }
    size.height = size.height.max(1.0);
    size
}

/// Keep one scrollable over a pinned strip or scrolling grid, preserving logical rows without
/// pixels and separating scroll pitch from atlas resolution.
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
    // A strip uses a full-height surface but requests exactly one logical row.
    let strip = state.strip_visible();
    let height = measured_rows(size, strip, columns).height;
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
    let missing = displayed.is_none();
    let empty = displayed
        .as_ref()
        .is_some_and(|(_, metadata)| metadata.is_empty());
    let surface: Element<'a, Message> = displayed.as_ref().map_or_else(
        || {
            crate::presentation_surface::labels::view(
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
            )
        },
        |(surface, metadata)| {
            crate::presentation_surface::labels::view(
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
                    placement: crate::presentation_surface::gallery::project(
                        &metadata.metadata,
                        state.featured(&metadata.metadata),
                    ),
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
                    state.inspected_image(metadata.metadata.dataset.identity),
                ),
                snapshot.is_some_and(|s| s.busy || s.renderpending),
            )
        },
    );
    // Keep one scrollable as the top input layer. In strip mode only its
    // scrollbar and virtual document move. The empty document yields
    // uncaptured clicks to the pinned surface beneath it. In grid mode
    // it owns the sheet itself and scrolls through fractional rows.
    let row_side = logical_geometry.row_extent();
    // Keep native atlas resolution independent of the filmstrip's scroll distance.
    let scroll_pitch = state.scroll_pitch(row_side);
    let (content, fixed) = if strip {
        let full = size.height.max(1.0);
        let rows = matching.div_ceil(display_columns.max(1));
        let document = full + rows.saturating_sub(1) as f32 * scroll_pitch;
        let sensor: Element<'_, Message> =
            iced::widget::space().width(Fill).height(document).into();
        (
            sensor,
            Some(crate::studio::gallery_rows::view(
                0.0,
                full,
                0.0,
                missing,
                empty,
                presentation_title.into(),
                surface,
            )),
        )
    } else {
        let top = first_row as f32 * row_side;
        let atlas_height = if matching == 0 {
            height
        } else {
            presented_grid.1 as f32 * row_side
        };
        (
            crate::studio::gallery_rows::view(
                top,
                atlas_height,
                (virtual_height - top - atlas_height).max(0.0),
                missing,
                empty,
                presentation_title.into(),
                surface,
            ),
            None,
        )
    };
    let scroll_capacity = maximum_extent.clone();
    let scroll_layer = scrollable(content)
        .id(super::GALLERY_WORKSPACE_ID)
        .direction(Direction::Vertical(
            Scrollbar::new()
                .width(crate::studio::SCROLLBAR_WIDTH)
                .scroller_width(crate::studio::SCROLLBAR_WIDTH),
        ))
        .style(crate::fluent_theme::scrollable_default)
        .on_scroll(move |viewport| {
            let offset = viewport.absolute_offset().y;
            let first_row = logical_geometry.first_row_for_offset(if strip {
                (offset / scroll_pitch + 0.5) * row_side
            } else {
                offset
            });
            let row_fraction = if strip {
                0.0
            } else {
                (offset / row_side).fract()
            };
            crate::integration_control::report_gallery_scroll("observed", || {
                [
                    f64::from(offset),
                    f64::from(scroll_pitch),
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
    let show_capacity = maximum_extent.clone();
    let viewport = crate::studio::gallery_viewport::view(
        outcome,
        crate::generated::EXPLORE_VISIBLE_ITEM_CAPACITY,
        scroll_layer.into(),
        fixed,
    );
    iced::widget::sensor(viewport)
        .key((
            snapshot.map_or(0, |snapshot| snapshot.dataset.identity),
            columns,
            maximum_extent.width,
            maximum_extent.height,
            strip,
        ))
        .on_show(move |size| Message::Measured {
            size: measured_rows(size, strip, columns),
            maximum_extent: show_capacity.clone(),
            columns,
        })
        .on_resize(move |size| Message::Measured {
            size: measured_rows(size, strip, columns),
            maximum_extent: maximum_extent.clone(),
            columns,
        })
        .into()
}

/// Display ready and total card counts with a safe denominator for empty results.
fn readiness((ready, total): (usize, usize)) -> Element<'static, Message> {
    crate::studio::gallery_readiness::view(ready, total, ready as f32 / total.max(1) as f32)
}

#[cfg(test)]
mod tests {
    use super::super::state;
    use super::*;
    use crate::view_model::test_support::explore_snapshot;

    #[test]
    fn visible_column_choices_and_native_admission_have_independent_limits() {
        assert!(COLUMN_CHOICES.iter().copied().eq(1..=10));
        let mut settings = crate::view::settings::installed_settings_model();
        let native = crate::generated::ExploreViewState::gallery_column_range();
        let mut state = state::State::default();
        for &columns in COLUMN_CHOICES.iter().chain(std::iter::once(native.end())) {
            update(
                &mut state,
                None,
                &mut settings,
                Message::ColumnsChanged(columns),
            )
            .unwrap();
            assert_eq!(
                settings
                    .draft
                    .as_ref()
                    .unwrap()
                    .workflows
                    .explore
                    .gallery_columns(),
                columns as u32
            );
        }
        assert!(*native.end() > 10);
    }

    #[test]
    fn gallery_navigation_and_options_wrap_with_their_control_ids() {
        use crate::view::explore;
        use crate::view::shared::scroll::FindControl;
        use iced::advanced::widget;
        use iced::advanced::widget::Operation;
        use iced_runtime::{UserInterface, user_interface::Cache};

        let mut renderer = crate::test_support::widgets::renderer();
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
            let [earlier, later, shuffle, columns, options] = [
                "explore.gallery.earlier",
                explore::GALLERY_LATER_ID,
                explore::RESHUFFLE_ID,
                "explore.gallery.columns",
                explore::GALLERY_OPTIONS_ID,
            ]
            .map(|id| bounds(id).unwrap());
            assert!(later.y >= earlier.y && shuffle.y >= later.y);
            assert!(
                columns.center_y() >= shuffle.center_y()
                    && options.center_y() >= columns.center_y()
            );
            assert!(!columns.intersects(&options));
            if width == 210.0 {
                assert!(options.y > earlier.y);
            }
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
        use crate::view::shared::scroll::FindControl;
        use iced::advanced::renderer::Renderer as _;
        use iced::advanced::widget::Operation;
        use iced::advanced::{Layout, layout, text, widget};
        type Paragraph = <iced::Renderer as text::Renderer>::Paragraph;
        fn caption(tree: &widget::Tree) -> Option<&Paragraph> {
            type Caption = widget::text::State<Paragraph>;
            if tree.tag == widget::tree::Tag::of::<Caption>() {
                Some(tree.state.downcast_ref::<Caption>().raw())
            } else {
                tree.children.iter().find_map(caption)
            }
        }
        let mut renderer = crate::test_support::widgets::renderer();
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
            let [label, bar] = ["explore.gallery.ready", "explore.gallery.progress"].map(|id| {
                let mut find = FindControl::new(id.into());
                element.as_widget_mut().operate(
                    &mut tree,
                    Layout::new(&node),
                    &renderer,
                    &mut widget::operation::black_box(&mut find),
                );
                let widget::operation::Outcome::Some(Some(control)) = find.finish() else {
                    panic!("missing {id}")
                };
                control.target
            });
            assert_eq!(
                bar.size(),
                Size::new(width.min(48.0), 5.0),
                "{width}: {bar:?}"
            );
            assert!(
                (bar.center_y() - label.center_y()).abs() < 0.01,
                "{width}: {bar:?} {label:?}"
            );
            assert!(
                (bar.x + bar.width - node.size().width).abs() < 0.01,
                "{width}: {bar:?} {label:?}"
            );
            let gap = width.min(53.0) - width.min(48.0);
            assert!(
                (bar.x - (label.x + label.width) - gap).abs() < 0.01,
                "{width}: {bar:?} {label:?}"
            );
            assert!(node.size().width <= width);
            if width == 400.0 {
                assert!(node.size().width < width);
            }
            let settled = caption(&tree).expect("readiness paragraph").clone();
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
                assert!(std::ptr::eq(
                    settled.buffer(),
                    caption(&tree).unwrap().buffer()
                ));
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
