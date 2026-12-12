pub mod fields;
pub mod gpu;
pub mod loading;
pub mod model_card;
pub mod output;
pub mod overlay_controls;
mod primary_action;
pub mod progress;

use crate::fluent_theme::Element;
use iced::widget::container;
use iced::{Fill, Length, Padding};

pub const SIDEBAR_PORTION: f32 = 0.19;
pub const WORKSPACE_PORTION: f32 = 0.62;
pub use crate::fluent_theme::{CARD_PADDING, FIELD_SPACING};
pub const SECTION_SPACING: f32 = 10.0;
pub const PRIMARY_ACTION_HEIGHT: f32 = 48.0;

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
}

const SHELL_REGIONS: [Region; 3] = [Region::Setup, Region::Center, Region::Diagnostics];
const CENTER_REGIONS: [Region; 2] = [Region::Workspace, Region::Advanced];
const AUDIT_REGIONS: [Region; 8] = [
    Region::Setup,
    Region::Center,
    Region::Workspace,
    Region::Advanced,
    Region::PrimaryAction,
    Region::Diagnostics,
    Region::FirstDiagnosticsCard,
    Region::PrimaryCard,
];
pub fn ordinary_pages() -> impl Iterator<Item = crate::generated::FeatureId> {
    crate::view::navigation::ORDER
        .into_iter()
        .filter(|page| *page != crate::generated::FeatureId::Explore)
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Layout {
    pub setup_width: f32,
    pub workspace_width: f32,
    pub diagnostics_width: f32,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Composition {
    page: crate::generated::FeatureId,
    layout: Layout,
}

impl Composition {
    pub const fn new(page: crate::generated::FeatureId, page_width: f32) -> Self {
        Self {
            page,
            layout: Layout {
                setup_width: page_width * SIDEBAR_PORTION,
                workspace_width: page_width * WORKSPACE_PORTION,
                diagnostics_width: page_width * SIDEBAR_PORTION,
            },
        }
    }

    pub const fn layout(self) -> Layout {
        self.layout
    }

    pub const fn center_width(self) -> f32 {
        self.layout.workspace_width
    }

    pub const fn shell_regions(self) -> &'static [Region] {
        &SHELL_REGIONS
    }

    pub fn center_regions(self) -> &'static [Region] {
        if self.inspector_settings() {
            &CENTER_REGIONS[..1]
        } else {
            &CENTER_REGIONS
        }
    }

    fn inspector_settings(self) -> bool {
        matches!(
            self.page,
            crate::generated::FeatureId::Live
                | crate::generated::FeatureId::Validate
                | crate::generated::FeatureId::Predict
                | crate::generated::FeatureId::Export
        )
    }

    pub fn audit_regions(self) -> &'static [Region] {
        match self.page {
            crate::generated::FeatureId::Live => &AUDIT_REGIONS[..7],
            crate::generated::FeatureId::Annotate => &AUDIT_REGIONS[..6],
            _ => &AUDIT_REGIONS,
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
                crate::generated::FeatureId::Train => "train.card.output",
                crate::generated::FeatureId::Validate => "validate.card.output",
                crate::generated::FeatureId::Predict => "predict.card.output",
                crate::generated::FeatureId::Export => "export.card.output",
                crate::generated::FeatureId::Live => "live.card.tools",
                _ => panic!("this workflow does not audit a diagnostics card"),
            },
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
    inspector: iced::widget::scrollable::ScrollPosition,
}

pub struct Regions<'a, Message> {
    page: crate::generated::FeatureId,
    setup: Element<'a, Message>,
    workspace: Element<'a, Message>,
    advanced: Element<'a, Message>,
    diagnostics: Option<Element<'a, Message>>,
    editor_footer: Option<(Element<'a, Message>, &'a EditorScroll)>,
}

impl<'a, Message: 'a> Regions<'a, Message> {
    pub fn new(
        page: crate::generated::FeatureId,
        setup: Element<'a, Message>,
        workspace: Element<'a, Message>,
        advanced: Element<'a, Message>,
        diagnostics: impl Into<Option<Element<'a, Message>>>,
    ) -> Self {
        Self {
            page,
            setup,
            workspace,
            advanced,
            diagnostics: diagnostics.into(),
            editor_footer: None,
        }
    }

    pub fn with_editor_footer(
        mut self,
        footer: Element<'a, Message>,
        scroll: &'a EditorScroll,
    ) -> Self {
        self.editor_footer = Some((footer, scroll));
        self
    }

    /// Compose Output and GPU with the workflow's optional tools.
    pub fn with_run_cards(
        mut self,
        model: &'a crate::view_model::ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        output: Element<'a, Message>,
        gpu_message: impl Fn(gpu::Message) -> Message + 'a,
    ) -> Self {
        let mut cards = iced::widget::column![
            output,
            gpu::view(self.page, model, settings).map(gpu_message)
        ]
        .spacing(SECTION_SPACING);
        if let Some(tools) = self.diagnostics.take() {
            cards = cards.push(tools);
        }
        self.diagnostics = Some(cards.into());
        self
    }

    pub fn render(self, page_width: f32) -> Element<'a, Message> {
        view(page_width, self)
    }
}

pub fn workspace<'a, Message: 'a>(
    surface: Option<crate::presentation_surface::Surface>,
    labels: crate::presentation_surface::labels::Source,
    settings: &'a crate::view::settings::SettingsModel,
    settings_enabled: bool,
    page: crate::generated::FeatureId,
    page_width: f32,
    map: impl Fn(crate::view::workspace::Message) -> Message + 'a,
    input: crate::workspace_input::Binding,
    repaint: bool,
) -> Element<'a, Message> {
    let aspect = settings.draft.as_ref().map_or(
        crate::generated::WorkspaceAspectRatio::Widescreen,
        |draft| draft.ui.workspaceaspectratio,
    );
    crate::view::workspace::view(
        surface,
        labels,
        aspect,
        settings_enabled,
        Composition::new(page, page_width).center_width(),
        input,
        crate::workspace_fps::enabled(settings),
        repaint,
    )
    .map(map)
}

pub fn update_workspace(
    settings: &mut crate::view::settings::SettingsModel,
    message: crate::view::workspace::Message,
) -> Result<Option<crate::view::settings::EditSchedule>, String> {
    match message {
        crate::view::workspace::Message::PointerPressed(_)
        | crate::view::workspace::Message::Gesture(_) => Ok(None),
        crate::view::workspace::Message::AspectSelected(aspect) => {
            crate::view::workspace::edit_aspect(settings, aspect).map(Some)
        }
    }
}

pub fn view<'a, Message: 'a>(
    page_width: f32,
    regions: Regions<'a, Message>,
) -> Element<'a, Message> {
    let composition = Composition::new(regions.page, page_width);
    let layout = composition.layout();
    let editor = regions.editor_footer.is_some();
    let height = if editor { Fill } else { Length::Shrink };
    let scroll = regions.editor_footer.as_ref().map(|(_, scroll)| *scroll);
    let pane = |content, id, position| -> Element<'a, Message> {
        if let Some(position) = position {
            iced::widget::scrollable(content)
                .remember(position)
                .id(id)
                .direction(iced::widget::scrollable::Direction::Vertical(
                    super::compact_scrollbar().spacing(0),
                ))
                .width(Fill)
                .height(Fill)
                .style(crate::fluent_theme::scrollable_default)
                .into()
        } else {
            content
        }
    };
    let setup = pane(
        regions.setup,
        "workflow.setup.scroll",
        scroll.map(|p| &p.setup),
    );
    let setup = match regions.editor_footer {
        Some((footer, _)) => iced::widget::column![setup, footer]
            .spacing(SECTION_SPACING)
            .height(Fill)
            .into(),
        None => setup,
    };
    let setup = iced::widget::keyed_column([(regions.page, setup)]).height(height);
    let mut workspace = Some(regions.workspace);
    let mut advanced = Some(
        container(iced::widget::keyed_column([(
            regions.page,
            regions.advanced,
        )]))
        .id(composition.stable_id(Region::Advanced)),
    );
    let center_content = composition.center_regions().iter().fold(
        iced::widget::Column::new()
            .spacing(SECTION_SPACING)
            .width(Fill)
            .height(height),
        |column, region| match region {
            Region::Workspace => column.push(
                container(workspace.take().expect("one workflow workspace"))
                    .width(Fill)
                    .height(height)
                    .id(composition.stable_id(*region)),
            ),
            Region::Advanced => column.push(advanced.take().expect("one workflow settings region")),
            _ => unreachable!("center composition contains only center regions"),
        },
    );
    let sidebar = |region, content, width| {
        container(content)
            .id(composition.stable_id(region))
            .padding(Padding {
                right: CARD_PADDING,
                bottom: CARD_PADDING,
                left: CARD_PADDING,
                ..Padding::ZERO
            })
            .width(Length::Fixed(width))
            .height(height)
            .style(crate::fluent_theme::container_sidebar)
    };
    let center = container(center_content)
        .id(composition.stable_id(Region::Center))
        .padding(Padding {
            right: CARD_PADDING,
            bottom: CARD_PADDING,
            left: CARD_PADDING,
            ..Padding::ZERO
        })
        .width(Length::Fixed(layout.workspace_width))
        .height(height)
        .style(crate::fluent_theme::container_sidebar);

    let mut setup = Some(sidebar(Region::Setup, setup, layout.setup_width));
    let mut center = Some(center);
    let mut diagnostics = regions.diagnostics.map(|content| {
        let mut content = iced::widget::column![content].spacing(SECTION_SPACING);
        if composition.inspector_settings() {
            let tools = advanced.take().expect("one inspector settings region");
            content = if editor && regions.page != crate::generated::FeatureId::Live {
                iced::widget::column![tools, content].spacing(SECTION_SPACING)
            } else {
                content.push(tools)
            };
        }
        sidebar(
            Region::Diagnostics,
            iced::widget::keyed_column([(
                regions.page,
                pane(
                    content.into(),
                    "workflow.inspector.scroll",
                    scroll.map(|p| &p.inspector),
                ),
            )])
            .height(height),
            layout.diagnostics_width,
        )
    });
    composition
        .shell_regions()
        .iter()
        .fold(
            iced::widget::Row::new()
                .spacing(0)
                .width(Length::Fixed(page_width))
                .height(height),
            |row, region| match region {
                Region::Setup => row.push(setup.take().expect("one setup region")),
                Region::Center => row.push(center.take().expect("one center region")),
                Region::Diagnostics => {
                    if let Some(content) = diagnostics.take() {
                        row.push(content)
                    } else {
                        row
                    }
                }
                _ => unreachable!("workflow shell contains only shell regions"),
            },
        )
        .into()
}

pub use primary_action::Activity as PrimaryActivity;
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
        for width in [1020.0, 1200.0, 1500.0] {
            let composition = Composition::new(crate::generated::FeatureId::Train, width);
            let layout = composition.layout();
            assert_eq!(layout.setup_width, width * 0.19);
            assert_eq!(layout.workspace_width, width * 0.62);
            assert_eq!(layout.diagnostics_width, width * 0.19);
            assert!(
                (layout.setup_width + layout.workspace_width + layout.diagnostics_width - width)
                    .abs()
                    < 0.001
            );
        }
        let composition = Composition::new(crate::generated::FeatureId::Train, 1200.0);
        assert_eq!(
            composition.shell_regions(),
            &[Region::Setup, Region::Center, Region::Diagnostics]
        );
        assert_eq!(
            composition.center_regions(),
            &[Region::Workspace, Region::Advanced]
        );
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
