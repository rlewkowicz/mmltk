use super::*;
use crate::presentation_surface::{self as surface, gallery};
use crate::studio::layout::{self, Number};
use crate::view::{explore, router};
use crate::view_model::test_support::{explore_presentation, gallery_layout, visual_frame};

fn input(
    app: &mut App,
    shell: &mut Shell,
    cursor: iced::Point,
    event: mouse::Event,
) -> Vec<explore::Outcome> {
    shell
        .widget_input(
            app,
            &[(Event::Mouse(event), mouse::Cursor::Available(cursor))],
        )
        .into_iter()
        .filter_map(|message| {
            let Message::Workspace(router::Message::Explore(message)) = message else {
                return None;
            };
            app.workspace
                .explore_editor()
                .update(&mut app.model, app.settings.state_mut(), message)
                .unwrap()
        })
        .collect()
}

fn row(outcomes: &[explore::Outcome]) -> Option<u32> {
    outcomes.iter().rev().find_map(|outcome| match outcome {
        explore::Outcome::ViewportChanged(request) => {
            assert_eq!(request.viewport.rowcount, 1);
            Some(request.viewport.firstrow)
        }
        _ => None,
    })
}

#[test]
fn pinned_gallery_keeps_scroll_and_selection_on_the_displayed_row() {
    let _cleanup = surface::TestRendererCleanup;
    surface::reset_test_releases();
    let (mut app, mut shell, _capture) = fixture(FeatureId::Explore);
    let (model, frame) = explore_presentation();
    app.model = model;
    for design in layout::choices() {
        layout::activate(&design.key);
        if layout::number(Number::StripHeight) <= 0.0 {
            continue;
        }
        let draft = app.settings.state_mut().draft.as_mut().unwrap();
        draft.ui.layoutkey.clone_from(&design.key);
        draft.workflows.explore.gridwidth = 4;
        let snapshot = app.model.explore.snapshot.as_mut().unwrap();
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.selectedimage = None;
        snapshot.order.matchingcount = 39;
        snapshot.dataset.imagecount = 39;
        snapshot.maximumatlasextent = crate::generated::VisualExtent {
            width: 2048,
            height: 2048,
        };
        let offer = |app: &mut App, shell: &mut Shell, first: u32, sequence: u64| {
            let snapshot = app.model.explore.snapshot.as_mut().unwrap();
            snapshot.order.visibleindices = (first * 4..(first * 4 + 4).min(39)).collect();
            snapshot.gallery.slots = snapshot
                .order
                .visibleindices
                .iter()
                .map(|&index| index != 37)
                .collect();
            let source = visual_frame(crate::generated::PresentationSourceKind::Explore, sequence);
            snapshot.viewport = crate::generated::ExploreViewport {
                columns: 4,
                rowcount: 1,
                firstrow: first,
                extent: source.extent.clone(),
            };
            gallery_layout(snapshot);
            snapshot.gallery.layout.roworigin = first % snapshot.gallery.layout.rowcapacity;
            let candidate = surface::FrameReady {
                content_sequence: sequence,
                presentation_revision: frame.presentation_revision + sequence,
                slot: (sequence % 2) as u32,
                ..frame
            };
            surface::metadata::install_explore(
                candidate,
                &crate::generated::ExploreImageMetadata::fixture(snapshot, source),
            );
            assert!(surface::accept_publication(candidate));
            surface::authorize_draw(Some(candidate));
            shell.present(app, surface::metadata::surface(candidate).unwrap());
            let (_, shown) = gallery::displayed().unwrap();
            assert_eq!(shown.metadata.viewport.firstrow, first);
            let area = shell.bounds(app, explore::GALLERY_WORKSPACE_ID);
            let sheet = gallery::Sheet::displayed(
                area,
                &shown.metadata,
                gallery::project(&shown.metadata, Some(first * 4)),
                1.0,
            );
            (area, sheet)
        };
        let (bounds, sheet) = offer(&mut app, &mut shell, 0, 2);
        let pitch = bounds.width / 4.0;
        let capacity = app
            .model
            .explore
            .snapshot
            .as_ref()
            .unwrap()
            .maximumatlasextent
            .clone();
        app.workspace.explore_editor().state_mut().measure_gallery(
            bounds.width,
            pitch.floor(),
            capacity,
            4,
        );
        for (index, point) in [sheet.feature.unwrap().1.center(), sheet.preview(0).center()]
            .into_iter()
            .enumerate()
        {
            let events = input(
                &mut app,
                &mut shell,
                point,
                mouse::Event::WheelScrolled {
                    delta: mouse::ScrollDelta::Pixels {
                        x: 0.0,
                        y: -pitch.min(layout::number(Number::StripHeight)),
                    },
                },
            );
            assert_eq!(row(&events), Some(index as u32 + 1));
        }
        let track = |fraction| {
            iced::Point::new(
                bounds.x + bounds.width - 2.0,
                bounds.y + bounds.height * fraction,
            )
        };
        let press = mouse::Event::ButtonPressed(mouse::Button::Left);
        let release = mouse::Event::ButtonReleased(mouse::Button::Left);
        let end = track(0.99);
        let mut drag = input(&mut app, &mut shell, track(0.35), press.clone());
        drag.extend(input(
            &mut app,
            &mut shell,
            end,
            mouse::Event::CursorMoved { position: end },
        ));
        drag.extend(input(&mut app, &mut shell, end, release.clone()));
        assert!(
            !drag
                .iter()
                .any(|outcome| matches!(outcome, explore::Outcome::ImageSelected(_)))
        );
        assert_eq!(row(&drag), Some(9));
        let (_, sheet) = offer(&mut app, &mut shell, 9, 3);
        for (point, expected) in [
            (sheet.feature.unwrap().1.center(), Some(36)),
            (sheet.preview(0).center(), Some(36)),
            (sheet.preview(1).center(), Some(37)),
            (sheet.preview(3).center(), None),
        ] {
            let events = input(&mut app, &mut shell, point, press.clone());
            let selected = events.iter().find_map(|outcome| match outcome {
                explore::Outcome::ImageSelected(id) => Some(*id),
                _ => None,
            });
            assert_eq!(selected, expected);
            input(&mut app, &mut shell, point, release.clone());
        }
        let position = sheet.preview(2).center();
        input(
            &mut app,
            &mut shell,
            position,
            mouse::Event::CursorMoved { position },
        );
        let clicked = input(
            &mut app,
            &mut shell,
            sheet.feature.unwrap().1.center(),
            press,
        );
        assert!(
            clicked
                .iter()
                .any(|event| matches!(event, explore::Outcome::ImageSelected(38)))
        );
        input(&mut app, &mut shell, position, release);
        surface::retire_samples();
    }
    layout::activate("");
}
