use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::controls::{choice, grid, toggle_cell};
use crate::view::shared::{CardHeading, card_section, card_section_divider};
use iced::widget::{column, container, row, slider, text};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ClickTool {
    Navigate,
    Pick,
    Seed(AssistSeedOperation),
    Brush(AssistSeedOperation),
}

impl Default for ClickTool {
    fn default() -> Self {
        Self::Navigate
    }
}

// Retained edits apply to the recipe available when the native pick or seed settles.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) enum RecipeEdit {
    ColorEnabled(bool),
    Fuzziness(f32),
    Spread(f32),
    BrushRadius(u16),
    BrushHardness(f32),
    IncludeEdges(bool),
    ClosedOnly(bool),
    SmoothMask(bool),
    ContourRadius(u8),
    DensityThreshold(f32),
    MaximumIslands(u16),
    MinimumIslandArea(u32),
    RemoveIslands(bool),
    FillHoles(bool),
    Feather(u16),
    Tolerance(AssistColorMember, AnnotationColorChannel, f32),
    EdgeAlgorithm(AssistEdgeAlgorithm),
    Kernel(u8),
    Smoothing(u8),
    GapRadius(u8),
    FillWhite(bool),
    HintFill(bool),
    HintTolerance(f32),
    HintGrowth(u16),
    HintDominant(bool),
    Low(f32),
    High(f32),
    Connected(bool),
    Connectivity(AssistConnectivity),
    Morphology(AssistMorphology),
    Radius(u16),
}

impl RecipeEdit {
    pub(crate) fn apply(self, recipe: &mut ImageAssistRecipe) {
        match self {
            Self::ColorEnabled(enabled) => recipe.color.enabled = enabled,
            Self::Fuzziness(value) => {
                let bound = AnnotationColor {
                    hue: value * 180.0,
                    saturation: value,
                    value,
                };
                recipe.color.outerminus = bound.clone();
                recipe.color.outerplus = bound;
                for member in [AssistColorMember::CoreMinus, AssistColorMember::CorePlus] {
                    let core = member.get_mut(&mut recipe.color);
                    core.hue = core.hue.min(value * 180.0);
                    core.saturation = core.saturation.min(value);
                    core.value = core.value.min(value);
                }
            }
            Self::Spread(value) => recipe.spread = value,
            Self::BrushRadius(value) => recipe.brushradius = value,
            Self::BrushHardness(value) => recipe.brushhardness = value,
            Self::IncludeEdges(value) => recipe.includeedges = value,
            Self::ClosedOnly(value) => recipe.closedonly = value,
            Self::SmoothMask(value) => recipe.smoothmask = value,
            Self::ContourRadius(value) => recipe.contourradius = value,
            Self::DensityThreshold(value) => recipe.densitythreshold = value,
            Self::MaximumIslands(value) => recipe.maximumislands = value,
            Self::MinimumIslandArea(value) => recipe.minimumislandarea = value,
            Self::RemoveIslands(value) => recipe.removeislands = value,
            Self::FillHoles(value) => recipe.fillholes = value,
            Self::Feather(value) => recipe.feather = value,
            Self::Tolerance(member, channel, value) => {
                *channel.get_mut(member.get_mut(&mut recipe.color)) = value;
            }
            Self::EdgeAlgorithm(algorithm) => {
                recipe.edge.algorithm = algorithm;
                let kernels = assist_edge_kernels(algorithm);
                if !kernels.contains(&recipe.edge.kernel) {
                    recipe.edge.kernel = kernels[0];
                }
                if algorithm == AssistEdgeAlgorithm::Canny {
                    recipe.edge.low = recipe.edge.low.min(recipe.edge.high);
                }
            }
            Self::Kernel(kernel) => recipe.edge.kernel = kernel,
            Self::Smoothing(radius) => recipe.edge.smoothing = radius,
            Self::GapRadius(radius) => recipe.edge.gapradius = radius,
            Self::FillWhite(value) => recipe.edge.fillwhite = value,
            Self::HintFill(enabled) => recipe.hint.enabled = enabled,
            Self::HintTolerance(tolerance) => recipe.hint.colortolerance = tolerance,
            Self::HintGrowth(growth) => recipe.hint.growth = growth,
            Self::HintDominant(dominant) => recipe.hint.dominantcomponent = dominant,
            Self::Low(low) => recipe.edge.low = low,
            Self::High(high) => recipe.edge.high = high,
            Self::Connected(connected) => recipe.connected = connected,
            Self::Connectivity(connectivity) => recipe.connectivity = connectivity,
            Self::Morphology(morphology) => {
                recipe.morphology = morphology;
                if morphology != AssistMorphology::None {
                    recipe.radius = recipe.radius.max(1);
                }
            }
            Self::Radius(radius) => recipe.radius = radius,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Slider {
    Fuzziness,
    Spread,
    BrushRadius,
    BrushHardness,
    Feather,
    ContourRadius,
    DensityThreshold,
    MaximumIslands,
    MinimumIslandArea,
    Tolerance(AssistColorMember, AnnotationColorChannel),
    Smoothing,
    GapRadius,
    HintTolerance,
    HintGrowth,
    Low,
    High,
    Radius,
    Opacity,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) enum Change {
    Recipe(RecipeEdit),
    Invert(bool),
    Opacity(f32),
}

impl Change {
    pub(crate) fn slider(self) -> Option<Slider> {
        match self {
            Self::Recipe(RecipeEdit::Fuzziness(_)) => Some(Slider::Fuzziness),
            Self::Recipe(RecipeEdit::Spread(_)) => Some(Slider::Spread),
            Self::Recipe(RecipeEdit::BrushRadius(_)) => Some(Slider::BrushRadius),
            Self::Recipe(RecipeEdit::BrushHardness(_)) => Some(Slider::BrushHardness),
            Self::Recipe(RecipeEdit::Feather(_)) => Some(Slider::Feather),
            Self::Recipe(RecipeEdit::ContourRadius(_)) => Some(Slider::ContourRadius),
            Self::Recipe(RecipeEdit::DensityThreshold(_)) => Some(Slider::DensityThreshold),
            Self::Recipe(RecipeEdit::MaximumIslands(_)) => Some(Slider::MaximumIslands),
            Self::Recipe(RecipeEdit::MinimumIslandArea(_)) => Some(Slider::MinimumIslandArea),
            Self::Recipe(RecipeEdit::Tolerance(member, channel, _)) => {
                Some(Slider::Tolerance(member, channel))
            }
            Self::Recipe(RecipeEdit::Smoothing(_)) => Some(Slider::Smoothing),
            Self::Recipe(RecipeEdit::GapRadius(_)) => Some(Slider::GapRadius),
            Self::Recipe(RecipeEdit::HintTolerance(_)) => Some(Slider::HintTolerance),
            Self::Recipe(RecipeEdit::HintGrowth(_)) => Some(Slider::HintGrowth),
            Self::Recipe(RecipeEdit::Low(_)) => Some(Slider::Low),
            Self::Recipe(RecipeEdit::High(_)) => Some(Slider::High),
            Self::Recipe(RecipeEdit::Radius(_)) => Some(Slider::Radius),
            Self::Opacity(_) => Some(Slider::Opacity),
            _ => None,
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) enum Message {
    AdvancedColor(bool),
    Edit(Change),
    Finish,
    ClickTool(ClickTool),
    Undo,
    Redo,
}

impl From<RecipeEdit> for Message {
    fn from(edit: RecipeEdit) -> Self {
        Self::Edit(Change::Recipe(edit))
    }
}

#[derive(Clone, Copy)]
enum OppositeBound {
    Lower(AssistColorMember),
    Upper(AssistColorMember),
}

struct ToleranceRow {
    id: &'static str,
    title: &'static str,
    member: AssistColorMember,
    opposite: OppositeBound,
}

impl ToleranceRow {
    const ROWS: [Self; 4] = {
        use AssistColorMember::{CoreMinus, CorePlus, OuterMinus, OuterPlus};
        [
            Self {
                id: "core.minus",
                title: "Core below",
                member: CoreMinus,
                opposite: OppositeBound::Upper(OuterMinus),
            },
            Self {
                id: "core.plus",
                title: "Core above",
                member: CorePlus,
                opposite: OppositeBound::Upper(OuterPlus),
            },
            Self {
                id: "outer.minus",
                title: "Falloff below",
                member: OuterMinus,
                opposite: OppositeBound::Lower(CoreMinus),
            },
            Self {
                id: "outer.plus",
                title: "Falloff above",
                member: OuterPlus,
                opposite: OppositeBound::Lower(CorePlus),
            },
        ]
    };

    fn range(
        &self,
        selection: &AssistColorSelection,
        channel: AnnotationColorChannel,
    ) -> std::ops::RangeInclusive<f32> {
        let native = bounds(channel.constraint());
        match self.opposite {
            OppositeBound::Lower(core) => *channel.get(core.get(selection))..=*native.end(),
            OppositeBound::Upper(outer) => *native.start()..=*channel.get(outer.get(selection)),
        }
    }
}

pub(crate) fn scalar<'a, M: Clone + 'a>(
    id: String,
    label: &str,
    value: f32,
    bounds: std::ops::RangeInclusive<f32>,
    step: f32,
    change: impl Fn(f32) -> M + Copy + 'a,
    release: M,
) -> Element<'a, M> {
    let displayed: Element<'a, M> = if step >= 1.0 {
        iced_aw::number_input(
            &(value as u32),
            *bounds.start() as u32..=*bounds.end() as u32,
            move |v| change(v as f32),
        )
        .id(format!("{id}.value"))
        .step(step as u32)
        .ignore_scroll(true)
        .ignore_buttons(true)
        .on_submit(release.clone())
        .width(84)
        .into()
    } else {
        iced_aw::number_input(&value, bounds.clone(), change)
            .id(format!("{id}.value"))
            .step(step)
            .typed_only(true)
            .on_submit(release.clone())
            .width(84)
            .into()
    };
    let field: Element<'a, M> = if bounds.start() < bounds.end() {
        slider(bounds, value, change)
            .step(step)
            .on_release(release)
            .into()
    } else {
        iced::widget::space().into()
    };
    grid(172.0, 2)
        .push(
            row![text(label.to_owned()).size(12).width(iced::Fill), displayed]
                .spacing(4)
                .align_y(iced::Center),
        )
        .push(container(field).id(id).center_y(iced::Length::Shrink))
        .into()
}

pub(crate) fn bounds(constraint: SettingsLeafConstraint) -> std::ops::RangeInclusive<f32> {
    constraint.minimum.expect("native lower bound") as f32
        ..=constraint.maximum.expect("native upper bound") as f32
}

pub(crate) struct Editor<'a> {
    pub advanced_color: bool,
    pub id: String,
    pub recipe: &'a ImageAssistRecipe,
    pub inverted: bool,
    pub opacity: f32,
    pub opacity_bounds: SettingsLeafConstraint,
    pub opacity_enabled: bool,
    pub tool: ClickTool,
    pub can_click: bool,
    pub can_redo: bool,
}

impl<'a> Editor<'a> {
    pub fn view(self) -> Element<'static, Message> {
        let recipe = self.recipe;
        let id = |part: &str| format!("{}.{}", self.id, part);
        let click = |name: &str, label: &str, tool: ClickTool, enabled: bool| {
            choice(
                id(name),
                label,
                self.tool == tool,
                enabled.then_some(Message::ClickTool(tool)),
            )
        };
        let swatch = crate::presentation_surface::labels::class_color(&recipe.color.swatch);
        let mut color = column![
            toggle_cell("Match a color", recipe.color.enabled, true, |enabled| {
                RecipeEdit::ColorEnabled(enabled).into()
            })
            .id(id("color")),
            row![
                container(text("     "))
                    .style(move |_| iced::widget::container::Style::default().background(swatch)),
                text(format!(
                    "H {:.1}°   S {:.2}   V {:.2}",
                    recipe.color.swatch.hue,
                    recipe.color.swatch.saturation,
                    recipe.color.swatch.value
                ))
            ]
            .spacing(6),
            grid(134.0, 2).extend([
                click("navigate", "Navigate", ClickTool::Navigate, true),
                click(
                    "pick",
                    "Pick color in image",
                    ClickTool::Pick,
                    self.can_click
                )
            ]),
        ]
        .spacing(6);
        if recipe.color.enabled {
            color = color.push(scalar(
                id("fuzziness"),
                "Color tolerance",
                recipe.color.outerplus.value,
                bounds(constraint_imageassistrecipespread()),
                0.01,
                |v| RecipeEdit::Fuzziness(v).into(),
                Message::Finish,
            ));
            color = color.push(choice(
                id("advanced-color"),
                if self.advanced_color {
                    "Hide advanced color matching"
                } else {
                    "Advanced color matching"
                },
                self.advanced_color,
                Some(Message::AdvancedColor(!self.advanced_color)),
            ));
            let mut advanced = column![
                text("Core is a full match. Falloff fades the match to zero.")
                    .size(12)
                    .style(crate::fluent_theme::text_secondary)
            ]
            .spacing(8);
            {
                let groups = ToleranceRow::ROWS
                    .iter()
                    .fold(grid(210.0, 2), |groups, tolerance| {
                        let mut controls = column![text(tolerance.title).size(14)].spacing(8);
                        for &channel in AnnotationColorChannel::ALL {
                            let (label, step) = match channel {
                                AnnotationColorChannel::Hue => ("Hue", 1.0),
                                AnnotationColorChannel::Saturation => ("Saturation", 0.01),
                                AnnotationColorChannel::Value => ("Value", 0.01),
                            };
                            let member = tolerance.member;
                            controls = controls.push(scalar(
                                id(&format!("{}.{label}", tolerance.id)),
                                label,
                                *channel.get(member.get(&recipe.color)),
                                tolerance.range(&recipe.color, channel),
                                step,
                                move |value| RecipeEdit::Tolerance(member, channel, value).into(),
                                Message::Finish,
                            ));
                        }
                        groups.push(container(controls).width(iced::Length::FillPortion(1)))
                    });
                advanced = advanced.push(groups);
            }
            color = color.push(crate::view::shared::disclosure(
                "assist.color.advanced",
                self.advanced_color,
                advanced,
            ));
        }
        let mut fields = column![
            card_section("Color match", CardHeading::H3, color),
            card_section_divider()
        ]
        .spacing(8);
        let mut edges = grid(102.0, 4);
        for &algorithm in ASSIST_EDGE_ALGORITHM_VALUES {
            edges = edges.push(choice(
                id(&format!("edge.{algorithm:?}")),
                match algorithm {
                    AssistEdgeAlgorithm::Bypass => "Off".into(),
                    _ => format!("{algorithm:?}"),
                },
                recipe.edge.algorithm == algorithm,
                Some(RecipeEdit::EdgeAlgorithm(algorithm).into()),
            ));
        }
        fields = fields.push(text("Edge detector").size(14)).push(edges);
        if recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass {
            let mut kernels = grid(90.0, 4);
            for &kernel in assist_edge_kernels(recipe.edge.algorithm) {
                kernels = kernels.push(choice(
                    id(&format!("kernel.{kernel}")),
                    format!("{kernel} × {kernel}"),
                    recipe.edge.kernel == kernel,
                    Some(RecipeEdit::Kernel(kernel).into()),
                ));
            }
            fields = fields.push(text("Kernel")).push(kernels).push(scalar(
                id("smoothing"),
                "Smooth image before finding edges (px)",
                f32::from(recipe.edge.smoothing),
                bounds(constraint_assistedgeselectionsmoothing()),
                1.0,
                |v| RecipeEdit::Smoothing(v as u8).into(),
                Message::Finish,
            ));
            let mut high = bounds(constraint_assistedgeselectionhigh());
            let canny = recipe.edge.algorithm == AssistEdgeAlgorithm::Canny;
            if canny {
                fields = fields.push(scalar(
                    id("low"),
                    "Low threshold",
                    recipe.edge.low,
                    *bounds(constraint_assistedgeselectionlow()).start()..=recipe.edge.high,
                    0.01,
                    |v| RecipeEdit::Low(v).into(),
                    Message::Finish,
                ));
                high = recipe.edge.low..=*high.end();
            }
            fields = fields.push(scalar(
                id("high"),
                if canny {
                    "High threshold"
                } else {
                    "Magnitude threshold"
                },
                recipe.edge.high,
                high,
                0.01,
                |v| RecipeEdit::High(v).into(),
                Message::Finish,
            ));
            fields = fields.push(scalar(
                id("edge-gap"),
                "Close edge gaps (px)",
                recipe.edge.gapradius as f32,
                bounds(constraint_assistedgeselectiongapradius()),
                1.0,
                |v| RecipeEdit::GapRadius(v as u8).into(),
                Message::Finish,
            ));
        }
        fields = fields
            .push(card_section_divider())
            .push(text("Smart fill").size(14))
            .push(toggle_cell("Fill from current mask", recipe.hint.enabled, true, |v| RecipeEdit::HintFill(v).into()).id(id("hint-fill")))
            .push(text("Use the current mask or selection as a hint. Grow matching colors toward edges, within the chosen area.")
                .size(12).style(crate::fluent_theme::text_secondary));
        if recipe.hint.enabled {
            let tolerance = bounds(constraint_assisthintfillcolortolerance());
            fields = fields
                .push(grid(195.0, 2).push(scalar(id("hint-tolerance"), "Color tolerance (%)", recipe.hint.colortolerance * 100.0,
                    *tolerance.start() * 100.0..=*tolerance.end() * 100.0, 1.0,
                    |v| RecipeEdit::HintTolerance(v / 100.0).into(), Message::Finish))
                .push(scalar(id("hint-growth"), "Maximum growth (px)", recipe.hint.growth as f32,
                    bounds(constraint_assisthintfillgrowth()), 1.0,
                    |v| RecipeEdit::HintGrowth(v as u16).into(), Message::Finish)))
                .push(toggle_cell("Keep the shape best supported by the hint", recipe.hint.dominantcomponent, true, |v| RecipeEdit::HintDominant(v).into()).id(id("hint-dominant")))
                .push(text("Color is sampled from the current mask with small outliers removed. Empty hints stay empty. Use a color or paint layer first to create a hint.")
                    .size(12).style(crate::fluent_theme::text_secondary));
        }
        fields = fields
            .push(card_section_divider())
            .push(text("Wand and paint").size(14))
            .push(
                toggle_cell(
                    "Limit selection with wand or paint",
                    recipe.connected,
                    true,
                    |v| RecipeEdit::Connected(v).into(),
                )
                .id(id("connected")),
            );
        if recipe.connected || recipe.hint.enabled {
            if recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass {
                fields = fields
                    .push(toggle_cell("Fill white areas instead", recipe.edge.fillwhite, true, |v| RecipeEdit::FillWhite(v).into()).id(id("fill-white")))
                    .push(text("Default: fill black areas, stopping at white edges. Flip to fill white areas and stop at black.")
                        .size(12).style(crate::fluent_theme::text_secondary));
            }
            let connectivity = ASSIST_CONNECTIVITY_VALUES
                .iter()
                .fold(grid(124.0, 2), |row, &v| {
                    row.push(choice(
                        id(&format!("connect.{v:?}")),
                        match v {
                            AssistConnectivity::Four => "4 neighbors",
                            AssistConnectivity::Eight => "8 neighbors",
                        },
                        recipe.connectivity == v,
                        Some(RecipeEdit::Connectivity(v).into()),
                    ))
                });
            fields = fields
                .push(connectivity)
                .push(
                    toggle_cell("Closed boundaries only", recipe.closedonly, true, |v| {
                        RecipeEdit::ClosedOnly(v).into()
                    })
                    .id(id("closed-only")),
                )
                .push(
                    toggle_cell(
                        "Include the edge boundary",
                        recipe.includeedges,
                        true,
                        |v| RecipeEdit::IncludeEdges(v).into(),
                    )
                    .id(id("include-edges")),
                );
        }
        if recipe.connected {
            let mut seeds = grid(125.0, 2);
            for &op in ASSIST_SEED_OPERATION_VALUES {
                seeds = seeds.push(click(
                    &format!("seed.{op:?}"),
                    match op {
                        AssistSeedOperation::Add => "Wand add",
                        AssistSeedOperation::Subtract => "Wand subtract",
                    },
                    ClickTool::Seed(op),
                    self.can_click
                        && (recipe.color.enabled
                            || recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass)
                        && recipe.seeds.len()
                            < constraint_imageassistrecipeseeds().maximum_items as usize,
                ));
            }
            let mut brushes = grid(125.0, 2);
            for &op in ASSIST_SEED_OPERATION_VALUES {
                brushes = brushes.push(click(
                    &format!("brush.{op:?}"),
                    match op {
                        AssistSeedOperation::Add => "Paint add",
                        AssistSeedOperation::Subtract => "Paint subtract",
                    },
                    ClickTool::Brush(op),
                    self.can_click
                        && recipe.seeds.len()
                            < constraint_imageassistrecipeseeds().maximum_items as usize,
                ));
            }
            fields = fields
                .push(text("Reject regions that reach the image or region boundary. Use Keep selected to remove everything outside your wand selection.")
                    .size(12).style(crate::fluent_theme::text_secondary))
                .push(seeds)
                .push(brushes)
                .push(grid(195.0, 3).push(scalar(
                    id("spread"),
                    "Solid coverage",
                    recipe.spread,
                    bounds(constraint_imageassistrecipespread()),
                    0.01,
                    |v| RecipeEdit::Spread(v).into(),
                    Message::Finish,
                ))
                .push(scalar(
                    id("brush-radius"),
                    "Paint radius (px)",
                    recipe.brushradius as f32,
                    bounds(constraint_imageassistrecipebrushradius()),
                    1.0,
                    |v| RecipeEdit::BrushRadius(v as u16).into(),
                    Message::Finish,
                ))
                .push(scalar(
                    id("brush-hardness"),
                    "Paint hardness",
                    recipe.brushhardness,
                    bounds(constraint_imageassistrecipebrushhardness()),
                    0.01,
                    |v| RecipeEdit::BrushHardness(v).into(),
                    Message::Finish,
                )))
                .push(
                    grid(134.0, 2).extend([
                        choice(
                            id("undo"),
                            "Undo selection",
                            false,
                            (!recipe.seeds.is_empty()).then_some(Message::Undo)
                        ),
                        choice(
                            id("redo"),
                            "Redo selection",
                            false,
                            self.can_redo.then_some(Message::Redo)
                        )
                    ]),
                );
            fields = fields.push(text("Click the image to add or subtract a connected area. Color and edges set its boundaries.")
                .size(12).style(crate::fluent_theme::text_secondary));
        }
        let mut morphology = grid(112.0, 4);
        for &v in ASSIST_MORPHOLOGY_VALUES {
            morphology = morphology.push(choice(
                id(&format!("morph.{v:?}")),
                match v {
                    AssistMorphology::None => "Off",
                    AssistMorphology::Grow => "Grow",
                    AssistMorphology::Shrink => "Shrink",
                    AssistMorphology::Close => "Fill gaps",
                },
                recipe.morphology == v,
                Some(RecipeEdit::Morphology(v).into()),
            ));
        }
        fields = fields
            .push(card_section_divider())
            .push(text("Shape and cleanup").size(14))
            .push(toggle_cell("Smooth mask contours", recipe.smoothmask, true, |v| RecipeEdit::SmoothMask(v).into()).id(id("smooth-mask")))
            .push(grid(195.0, 2).push(scalar(id("contour-radius"), "Contour smoothing (px)", recipe.contourradius as f32,
                bounds(constraint_imageassistrecipecontourradius()), 1.0,
                |v| RecipeEdit::ContourRadius(v as u8).into(), Message::Finish))
            .push(scalar(id("density-threshold"), "Smoothed mask density (%)", recipe.densitythreshold * 100.0,
                bounds(constraint_imageassistrecipedensitythreshold()).start() * 100.0..=bounds(constraint_imageassistrecipedensitythreshold()).end() * 100.0, 1.0,
                |v| RecipeEdit::DensityThreshold(v / 100.0).into(), Message::Finish)))
            .push(toggle_cell("Filter islands", recipe.removeislands, true, |v| RecipeEdit::RemoveIslands(v).into()).id(id("remove-islands")))
            .push(grid(195.0, 2).push(scalar(id("maximum-islands"), "Maximum islands to keep", recipe.maximumislands as f32,
                bounds(constraint_imageassistrecipemaximumislands()), 1.0,
                |v| RecipeEdit::MaximumIslands(v as u16).into(), Message::Finish))
            .push(scalar(id("minimum-island-area"), "Minimum island size (pixels)", recipe.minimumislandarea as f32,
                bounds(constraint_imageassistrecipeminimumislandarea()), 1.0,
                |v| RecipeEdit::MinimumIslandArea(v as u32).into(), Message::Finish)))
            .push(toggle_cell("Fill enclosed holes", recipe.fillholes, true, |v| RecipeEdit::FillHoles(v).into()).id(id("fill-holes")))
            .push(text("Full-resolution pixels. Cleanup changes the mask and saved labels; preview opacity only changes its appearance.")
                .size(12).style(crate::fluent_theme::text_secondary))
            .push(morphology);
        if recipe.morphology != AssistMorphology::None {
            fields = fields.push(scalar(
                id("radius"),
                "Radius (px)",
                f32::from(recipe.radius),
                1.0..=*bounds(constraint_imageassistreciperadius()).end(),
                1.0,
                |v| RecipeEdit::Radius(v as u16).into(),
                Message::Finish,
            ));
        }
        fields = fields.push(scalar(
            id("feather"),
            "Feather / bleed (px)",
            recipe.feather as f32,
            bounds(constraint_imageassistrecipefeather()),
            1.0,
            |v| RecipeEdit::Feather(v as u16).into(),
            Message::Finish,
        ));
        fields = fields.push(
            toggle_cell(
                "Invert selection within the chosen area",
                self.inverted,
                true,
                |v| Message::Edit(Change::Invert(v)),
            )
            .id(id("inverted")),
        );
        if self.opacity_enabled {
            fields = fields.push(scalar(
                id("opacity"),
                "Preview opacity",
                self.opacity,
                bounds(self.opacity_bounds),
                0.01,
                |v| Message::Edit(Change::Opacity(v)),
                Message::Finish,
            ));
        }
        fields.into()
    }
}

#[cfg(test)]
pub(crate) fn check_toggle_input<M>(
    mut view: Element<'_, M>,
    id: String,
    width: f32,
    enabled: bool,
    expected: impl Fn(&M) -> bool,
) {
    use crate::view::shared::scroll::FindControl;
    use iced::advanced::{
        Layout, Shell, layout,
        renderer::Headless,
        widget::{self, Operation},
    };
    use iced::{Event, keyboard, mouse, touch};
    let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
        Default::default(),
        Some("wgpu"),
    ))
    .unwrap();
    let mut tree = widget::Tree::new(&view);
    tree.diff(&mut view);
    let node = view.as_widget_mut().layout(
        &mut tree,
        &renderer,
        &layout::Limits::new(iced::Size::ZERO, iced::Size::new(width, f32::INFINITY)),
    );
    let layout = Layout::new(&node);
    let mut find = FindControl::new(id.clone().into());
    view.as_widget_mut().operate(
        &mut tree,
        layout,
        &renderer,
        &mut widget::operation::black_box(&mut find),
    );
    let widget::operation::Outcome::Some(Some(bounds)) = find.finish() else {
        panic!("Missing {id}")
    };
    assert!(
        bounds.target.width > width * 0.7,
        "{id} must fill its available row"
    );
    let position = iced::Point::new(
        bounds.target.x + bounds.target.width - 2.0,
        bounds.target.center_y(),
    );
    let key = |named, code| {
        let key = keyboard::Key::Named(named);
        Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: keyboard::key::Physical::Code(code),
            location: keyboard::Location::Standard,
            modifiers: keyboard::Modifiers::empty(),
            text: None,
            repeat: false,
        })
    };
    view.as_widget_mut().operate(
        &mut tree,
        layout,
        &renderer,
        &mut widget::operation::focusable::focus(id.into()),
    );
    for events in [
        vec![key(keyboard::key::Named::Enter, keyboard::key::Code::Enter)],
        vec![key(keyboard::key::Named::Space, keyboard::key::Code::Space)],
        vec![
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
        ],
        vec![
            Event::Touch(touch::Event::FingerPressed {
                id: touch::Finger(1),
                position,
            }),
            Event::Touch(touch::Event::FingerLifted {
                id: touch::Finger(1),
                position,
            }),
        ],
    ] {
        let mut messages = Vec::new();
        for event in events {
            view.as_widget_mut().update(
                &mut tree,
                &event,
                layout,
                mouse::Cursor::Available(position),
                &renderer,
                &mut Shell::new(
                    &iced::window::Headless,
                    iced_runtime::core::shell::Waker::noop(),
                    &mut messages,
                ),
                &layout.bounds(),
            );
        }
        assert_eq!(messages.len(), usize::from(enabled));
        assert!(messages.iter().all(&expected));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn asymmetric_tolerance_rows_keep_the_opposite_bound_and_sampled_color() {
        use AssistColorMember::*;
        let mut recipe = default_imageassistrecipe().unwrap();
        let color = |hue, saturation, value| AnnotationColor {
            hue,
            saturation,
            value,
        };
        recipe.color.swatch = color(80.0, 0.9, 1.0);
        recipe.color.coreminus = color(5.0, 0.1, 0.2);
        recipe.color.coreplus = color(10.0, 0.2, 0.3);
        recipe.color.outerminus = color(30.0, 0.4, 0.5);
        recipe.color.outerplus = color(60.0, 0.7, 0.8);
        let selection = &recipe.color;
        for (row, (member, lower, upper)) in ToleranceRow::ROWS.iter().zip([
            (CoreMinus, None, Some(&selection.outerminus)),
            (CorePlus, None, Some(&selection.outerplus)),
            (OuterMinus, Some(&selection.coreminus), None),
            (OuterPlus, Some(&selection.coreplus), None),
        ]) {
            assert_eq!(row.member, member);
            for &channel in AnnotationColorChannel::ALL {
                let native = bounds(channel.constraint());
                let range = row.range(selection, channel);
                assert_eq!(
                    range.start(),
                    lower.map_or(native.start(), |color| channel.get(color))
                );
                assert_eq!(
                    range.end(),
                    upper.map_or(native.end(), |color| channel.get(color))
                );
                let mut edited = recipe.clone();
                let value = (range.start() + range.end()) / 2.0;
                RecipeEdit::Tolerance(member, channel, value).apply(&mut edited);
                assert_eq!(*channel.get(member.get(&edited.color)), value);
                *channel.get_mut(member.get_mut(&mut edited.color)) =
                    *channel.get(member.get(selection));
                assert_eq!(edited, recipe);
            }
        }
    }

    #[test]
    fn recipe_choices_apply_their_compound_transitions_to_current_values() {
        use RecipeEdit::*;
        let mut recipe = default_imageassistrecipe().unwrap();
        for edit in [
            EdgeAlgorithm(AssistEdgeAlgorithm::Sobel),
            Kernel(5),
            High(0.2),
            Low(0.8),
            EdgeAlgorithm(AssistEdgeAlgorithm::Canny),
            Morphology(AssistMorphology::Grow),
        ] {
            edit.apply(&mut recipe);
        }
        assert_eq!(
            (
                recipe.edge.algorithm,
                recipe.edge.kernel,
                recipe.edge.low,
                recipe.edge.high
            ),
            (
                AssistEdgeAlgorithm::Canny,
                assist_edge_kernels(AssistEdgeAlgorithm::Canny)[0],
                0.2,
                0.2
            )
        );
        assert_eq!(recipe.radius, 1);
        Radius(7).apply(&mut recipe);
        Morphology(AssistMorphology::Close).apply(&mut recipe);
        assert_eq!(recipe.radius, 7);
    }
}
