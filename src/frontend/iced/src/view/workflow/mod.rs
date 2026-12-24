pub mod fields;
pub mod gpu;
pub mod loading;
pub mod model_card;
pub mod output;
pub mod overlay_controls;
mod primary_action;
pub mod progress;

use crate::fluent_theme::Element;
use crate::message::Message as AppMessage;

use crate::studio::layout::{Number, number};

pub(crate) fn work_padding() -> f32 {
    number(Number::WorkPadding)
}

/// Native viewports, scroll sensors and authored pane hosts need the same visible
/// content width. Floating panes take no space in the document row.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct PaneLayout {
    pub(crate) setup: f32,
    pub(crate) center: f32,
    pub(crate) inspector: f32,
    pub(crate) drawer: bool,
    pub(crate) command: bool,
}

impl PaneLayout {
    pub(crate) fn new(width: f32) -> Self {
        let drawer_width = number(Number::DrawerWidth);
        let drawer = drawer_width > 0.0;
        let available = (width - number(Number::PaneGap) * if drawer { 1.0 } else { 2.0 }).max(1.0);
        // CSS resolves percentages against the containing block. The minimum
        // wins if the author sets a conflicting maximum.
        let bounded =
            |portion, min, max| (width * number(portion)).min(number(max)).max(number(min));
        let inspector = bounded(
            Number::InspectorPortion,
            Number::InspectorMin,
            Number::InspectorMax,
        )
        .min(available * 0.5);
        let side = if drawer {
            0.0
        } else {
            bounded(
                Number::SidebarPortion,
                Number::SidebarMin,
                Number::SidebarMax,
            )
            .min(available * 0.4)
        };
        Self {
            setup: if drawer {
                drawer_width.min(width)
            } else {
                side
            },
            center: available - inspector - side,
            inspector,
            drawer,
            command: number(Number::CommandHeight) > 0.0,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Region {
    Setup,
    Center,
    Workspace,
    Advanced,
    Diagnostics,
    PrimaryAction,
    PrimaryCard,
    FirstDiagnosticsCard,
    TrainingPlots,
    TrainingOutput,
}

const AUDIT_REGIONS: [Region; 10] = [
    Region::Setup,
    Region::Center,
    Region::Workspace,
    Region::Advanced,
    Region::PrimaryAction,
    Region::Diagnostics,
    Region::FirstDiagnosticsCard,
    Region::PrimaryCard,
    Region::TrainingPlots,
    Region::TrainingOutput,
];
pub fn ordinary_pages() -> impl Iterator<Item = crate::generated::FeatureId> {
    crate::view::navigation::order()
        .into_iter()
        .filter(|page| WorkflowAction::supports(*page))
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Composition {
    page: crate::generated::FeatureId,
    page_width: f32,
}

impl Composition {
    pub const fn new(page: crate::generated::FeatureId, page_width: f32) -> Self {
        Self { page, page_width }
    }

    pub fn center_width(self) -> f32 {
        PaneLayout::new(self.page_width).center
    }

    pub fn audit_regions(self) -> &'static [Region] {
        match self.page {
            crate::generated::FeatureId::Live => &AUDIT_REGIONS[..7],
            crate::generated::FeatureId::Annotate => &AUDIT_REGIONS[..6],
            crate::generated::FeatureId::Train => &AUDIT_REGIONS,
            _ => &AUDIT_REGIONS[..8],
        }
    }

    pub const fn stable_id(self, region: Region) -> &'static str {
        match region {
            Region::Setup => "workflow.setup",
            Region::Center => "workflow.workspace_and_advanced",
            Region::Workspace => "workflow.workspace",
            Region::Advanced => "workflow.advanced",
            Region::Diagnostics => "workflow.diagnostics",
            Region::PrimaryCard => match self.page {
                crate::generated::FeatureId::Train => "train.card.dataset",
                crate::generated::FeatureId::Validate => "validate.card.inputs",
                crate::generated::FeatureId::Predict => "predict.card.inputs",
                crate::generated::FeatureId::Export => "export.card.formats",
                _ => panic!("this workflow does not audit a preceding primary card"),
            },
            Region::FirstDiagnosticsCard => match self.page {
                crate::generated::FeatureId::Train => "train.card.summary",
                crate::generated::FeatureId::Validate => "validate.card.output",
                crate::generated::FeatureId::Predict => "predict.card.output",
                crate::generated::FeatureId::Export => "export.card.output",
                crate::generated::FeatureId::Live => "live.card.ttd",
                _ => panic!("this workflow does not audit a diagnostics card"),
            },
            Region::TrainingPlots => "train.card.plots",
            Region::TrainingOutput => "train.card.output",
            Region::PrimaryAction => match self.page {
                crate::generated::FeatureId::Train => "train.primary",
                crate::generated::FeatureId::Validate => "validate.primary",
                crate::generated::FeatureId::Predict => "predict.primary",
                crate::generated::FeatureId::Live => "live.primary",
                crate::generated::FeatureId::Annotate => "annotation.save",
                crate::generated::FeatureId::Export => "export.primary",
                crate::generated::FeatureId::Explore => "explore.open",
            },
        }
    }

    pub fn next_ordinary_page(self) -> Option<crate::generated::FeatureId> {
        let mut pages = ordinary_pages();
        pages.find(|page| *page == self.page)?;
        pages.next()
    }
}

#[derive(Default)]
pub struct EditorScroll {
    setup: iced::widget::scrollable::ScrollPosition,
    center: iced::widget::scrollable::ScrollPosition,
    inspector: iced::widget::scrollable::ScrollPosition,
}

/// A compute page supplies its own event constructors and page-specific
/// panels. Admission, GPU, inspector order and routing use one workflow key.
pub(super) struct Run<'a, M> {
    pub feature: crate::generated::FeatureId,
    pub start: M,
    pub stop: M,
    pub gpu: fn(gpu::Message) -> M,
    pub setup: Element<'a, AppMessage>,
    pub workspace: Element<'a, M>,
    pub advanced: Element<'a, M>,
    pub summary: Option<Element<'a, M>>,
    pub output: Element<'a, M>,
    pub tools: Option<Element<'a, AppMessage>>,
}

impl<'a, M: Clone + 'a> Run<'a, M> {
    pub fn render(
        self,
        model: &'a crate::view_model::ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        route: impl Fn(M) -> AppMessage + Copy + 'a,
        width: f32,
        scroll: &'a EditorScroll,
    ) -> Element<'a, AppMessage> {
        let inspector = crate::studio::run_cards::view(
            self.summary.map(|panel| panel.map(route)),
            self.output.map(route),
            gpu::view(self.feature, model, settings).map(move |message| route((self.gpu)(message))),
            self.tools,
        );
        let action = primary_action::compute(self.feature, model, settings, self.start, self.stop);
        Regions::new(
            self.feature,
            self.setup,
            self.workspace.map(route),
            self.advanced.map(route),
            inspector,
            action.map(route),
            scroll,
        )
        .render(width, settings.draft.as_ref())
    }
}

pub struct Regions<'a, Message> {
    page: crate::generated::FeatureId,
    setup: Element<'a, Message>,
    workspace: Element<'a, Message>,
    advanced: Element<'a, Message>,
    diagnostics: Element<'a, Message>,
    footer: Element<'a, Message>,
    scroll: &'a EditorScroll,
}

impl<'a, Message: Clone + 'a> Regions<'a, Message> {
    pub fn new(
        page: crate::generated::FeatureId,
        setup: Element<'a, Message>,
        workspace: Element<'a, Message>,
        advanced: Element<'a, Message>,
        diagnostics: Element<'a, Message>,
        footer: Element<'a, Message>,
        scroll: &'a EditorScroll,
    ) -> Self {
        Self {
            page,
            setup,
            workspace,
            advanced,
            diagnostics,
            footer,
            scroll,
        }
    }

    pub fn render(
        self,
        page_width: f32,
        draft: Option<&crate::generated::GuiSettingsState>,
    ) -> Element<'a, Message> {
        let panes = PaneLayout::new(page_width);
        let summary = if panes.command {
            crate::studio::Weights::caption(self.page, draft)
        } else {
            String::new()
        };
        crate::studio::editor_workspace::view(
            self.page,
            page_width,
            panes,
            summary,
            crate::view::navigation::label(self.page).into(),
            &self.scroll.setup,
            &self.scroll.center,
            &self.scroll.inspector,
            self.setup,
            self.workspace,
            self.advanced,
            self.diagnostics,
            self.footer,
        )
    }
}

pub fn workspace<'a, Message: 'a>(
    surface: Option<crate::presentation_surface::Surface>,
    labels: crate::presentation_surface::labels::Source,
    settings: &'a crate::view::settings::SettingsModel,
    page: crate::generated::FeatureId,
    page_width: f32,
    map: impl Fn(crate::view::workspace::Message) -> Message + 'a,
    input: crate::workspace_input::Binding,
    repaint: bool,
) -> Element<'a, Message> {
    crate::view::workspace::view(
        surface,
        labels,
        Composition::new(page, page_width).center_width(),
        input,
        crate::workspace_fps::enabled(settings),
        repaint,
    )
    .map(map)
}

pub use primary_action::Activity as PrimaryActivity;
pub(crate) use primary_action::WorkflowAction;
pub use primary_action::view as primary_action;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn editors_keep_focus_and_selection_only_while_their_key_exists() {
        use iced::advanced::widget::Tree;
        use iced::widget::text_input;
        type InputState =
            text_input::State<<iced::Renderer as iced::advanced::text::Renderer>::Paragraph>;
        let mut tree = Tree::empty();
        let rebuild = |tree: &mut Tree, keys: &[u8]| {
            let mut column: Element<'_, String> =
                iced::widget::keyed_column(keys.iter().map(|&key| {
                    let field =
                        iced::widget::TextInput::new("", "sample").on_input(std::convert::identity);
                    (key, field.into())
                }))
                .into();
            tree.diff(column.as_widget_mut());
        };
        let input = |child: &Tree| {
            let editor = child.state.downcast_ref::<InputState>();
            let selection = editor.cursor().selection(&text_input::Value::new("sample"));
            (editor.is_focused(), selection)
        };
        rebuild(&mut tree, &[1]);
        let editor = tree.children[0].state.downcast_mut::<InputState>();
        editor.focus();
        editor.select_range(1, 4);
        for (keys, position) in [
            (&[1][..], 0),
            (&[2, 1, 3][..], 1),
            (&[3, 2, 1][..], 2),
            (&[1][..], 0),
        ] {
            rebuild(&mut tree, keys);
            for (index, child) in tree.children.iter().enumerate() {
                let expected = if index == position {
                    (true, Some((1, 4)))
                } else {
                    (false, None)
                };
                assert_eq!(input(child), expected);
            }
        }
        rebuild(&mut tree, &[4]);
        assert_eq!(input(&tree.children[0]), (false, None));
    }

    #[test]
    fn keyed_regions_reconcile_empty_and_nested_widget_state() {
        let mut tree = iced::advanced::widget::Tree::empty();
        for count in [0, 2, 1, 0, 3, 0] {
            let content: Element<'_, ()> = if count == 0 {
                iced::widget::space().width(10).height(10).into()
            } else {
                iced::widget::keyed_column(
                    (0..count).map(|key| (key, iced::widget::text(format!("Detail {key}")).into())),
                )
                .into()
            };
            let expected = content.as_widget().tag();
            let mut region: Element<'_, ()> =
                iced::widget::keyed_column([(crate::generated::FeatureId::Train, content)]).into();
            tree.diff(region.as_widget_mut());
            assert_eq!(tree.children.len(), 1);
            assert_eq!(tree.children[0].tag, expected);
            assert_eq!(tree.children[0].children.len(), count);
        }
    }

    #[test]
    fn ordinary_pages_use_the_reference_column_order_and_widths() {
        let composition = Composition::new(crate::generated::FeatureId::Train, 1200.0);
        use iced::advanced::renderer::Headless;
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("workflow renderer");
        for width in [1020.0, 1200.0, 1500.0] {
            for feature in ordinary_pages() {
                let cell = || -> Element<'static, ()> { iced::widget::text("content").into() };
                let scroll = EditorScroll::default();
                let regions =
                    Regions::new(feature, cell(), cell(), cell(), cell(), cell(), &scroll);
                let snapshot = crate::gui_inspector::Snapshot::inspect(
                    regions.render(width, None),
                    &renderer,
                    iced::Size::new(width, 900.0),
                );
                let columns = [
                    "workflow.setup",
                    "workflow.workspace_and_advanced",
                    "workflow.diagnostics",
                ];
                let center = ["workflow.workspace", "workflow.advanced"];
                assert_eq!(snapshot.region_order(&columns), columns);
                let widths = columns.map(|id| snapshot.region_width(id).expect("mounted region"));
                let space = width - 2.0 * number(Number::PaneGap);
                let panes = PaneLayout::new(width);
                for (actual, expected) in
                    widths
                        .into_iter()
                        .zip([panes.setup, panes.center, panes.inspector])
                {
                    assert!(
                        (actual - expected).abs() < 0.001,
                        "{feature:?} at {width}: {widths:?}"
                    );
                }
                assert!(
                    (widths[1] - Composition::new(feature, width).center_width()).abs() < 0.001
                );
                assert!((widths.iter().sum::<f32>() - space).abs() < 0.001);
                let in_setup = matches!(
                    feature,
                    crate::generated::FeatureId::Predict
                        | crate::generated::FeatureId::Validate
                        | crate::generated::FeatureId::Export
                );
                let expected_order = if in_setup {
                    [center[1], center[0]]
                } else {
                    center
                };
                assert_eq!(snapshot.region_order(&center), expected_order);
                assert!(snapshot.within("workflow.workspace", columns[1]));
                // Live keeps its settings in the scrolling tools pane.
                let advanced_owner = if in_setup {
                    columns[0]
                } else if feature == crate::generated::FeatureId::Live {
                    columns[2]
                } else {
                    columns[1]
                };
                assert!(snapshot.within("workflow.advanced", advanced_owner));
            }
        }
        assert_eq!(
            composition.audit_regions(),
            &[
                // CLEANUP-IGNORE: Independent expected inventory; reusing AUDIT_REGIONS would make this assertion tautological.
                Region::Setup,
                Region::Center,
                Region::Workspace,
                Region::Advanced,
                Region::PrimaryAction,
                Region::Diagnostics,
                Region::FirstDiagnosticsCard,
                Region::PrimaryCard,
                Region::TrainingPlots,
                Region::TrainingOutput,
            ]
        );
    }

    #[test]
    fn all_six_ordinary_pages_have_the_complete_region_inventory() {
        assert_eq!(ordinary_pages().count(), 6);
        let pages = ordinary_pages().collect::<Vec<_>>();
        for (index, page) in pages.iter().enumerate() {
            assert_eq!(
                Composition::new(*page, 1020.0).next_ordinary_page(),
                pages.get(index + 1).copied()
            );
        }
        assert_eq!(
            Composition::new(crate::generated::FeatureId::Explore, 1020.0).next_ordinary_page(),
            None
        );
        for page in ordinary_pages() {
            assert_ne!(page, crate::generated::FeatureId::Explore);
            let composition = Composition::new(page, 1200.0);
            assert_eq!(
                composition.audit_regions().len(),
                match page {
                    crate::generated::FeatureId::Train => 10,
                    crate::generated::FeatureId::Live => 7,
                    crate::generated::FeatureId::Annotate => 6,
                    _ => 8,
                }
            );
            assert!(composition.audit_regions().contains(&Region::Diagnostics));
            for region in composition.audit_regions() {
                assert!(!composition.stable_id(*region).is_empty());
            }
        }
        assert_eq!(
            Composition::new(crate::generated::FeatureId::Annotate, 0.0).next_ordinary_page(),
            None
        );
    }
}
