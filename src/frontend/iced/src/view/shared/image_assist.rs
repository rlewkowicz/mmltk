use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{CardHeading, card_section, card_section_divider};
use iced::widget::{button, checkbox, column, container, row, slider, text};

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
    Feather(u16),
    Tolerance(AssistColorMember, AnnotationColorChannel, f32),
    EdgeAlgorithm(AssistEdgeAlgorithm),
    Kernel(u8),
    Smoothing(u8),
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
    Tolerance(AssistColorMember, AnnotationColorChannel),
    Smoothing,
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
            Self::Recipe(RecipeEdit::Tolerance(member, channel, _)) => {
                Some(Slider::Tolerance(member, channel))
            }
            Self::Recipe(RecipeEdit::Smoothing(_)) => Some(Slider::Smoothing),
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

pub(crate) fn choice<'a, M: Clone + 'a>(
    id: String,
    label: impl Into<String>,
    selected: bool,
    action: Option<M>,
) -> Element<'a, M> {
    container(
        button(text(label.into()))
            .style(if selected {
                crate::fluent_theme::button_primary
            } else {
                crate::fluent_theme::button_secondary
            })
            .on_press_maybe(action),
    )
    .id(id)
    .into()
}

pub(crate) fn scalar<'a, M: Clone + 'a>(
    id: String,
    label: &str,
    value: f32,
    bounds: std::ops::RangeInclusive<f32>,
    step: f32,
    change: impl Fn(f32) -> M + 'a,
    release: M,
) -> Element<'a, M> {
    let field: Element<'a, M> = if bounds.start() < bounds.end() {
        slider(bounds, value, change)
            .step(step)
            .on_release(release)
            .into()
    } else {
        text(format!("{value:.2}")).into()
    };
    column![
        row![
            text(label.to_owned()).size(12),
            iced::widget::space::horizontal(),
            text(format!("{value:.2}")).size(12)
        ],
        container(field).id(id)
    ]
    .spacing(4)
    .into()
}

pub(crate) fn bounds(constraint: SettingsLeafConstraint) -> std::ops::RangeInclusive<f32> {
    constraint.minimum.expect("native lower bound") as f32
        ..=constraint.maximum.expect("native upper bound") as f32
}

pub(crate) struct Editor<'a> {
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
            container(
                checkbox(recipe.color.enabled)
                    .label("Match a color")
                    .on_toggle(|enabled| RecipeEdit::ColorEnabled(enabled).into())
            )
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
            row![
                click("navigate", "Navigate", ClickTool::Navigate, true),
                click(
                    "pick",
                    "Pick color in image",
                    ClickTool::Pick,
                    self.can_click
                )
            ]
            .spacing(4)
            .wrap(),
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
            color = color.push(
                text("Core is a full match. Falloff fades the match to zero.")
                    .size(12)
                    .style(crate::fluent_theme::text_secondary),
            );
            for pair in ToleranceRow::ROWS.chunks(2) {
                let groups = pair.iter().fold(row![].spacing(16), |groups, tolerance| {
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
                color = color.push(groups);
            }
        }
        let mut fields = column![
            card_section("Color match", CardHeading::H3, color),
            card_section_divider()
        ]
        .spacing(8);
        let mut edges = row![].spacing(4);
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
        fields = fields
            .push(text("Edge detector").size(14))
            .push(edges.wrap());
        if recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass {
            let mut kernels = row![text("Kernel")].spacing(4);
            for &kernel in assist_edge_kernels(recipe.edge.algorithm) {
                kernels = kernels.push(choice(
                    id(&format!("kernel.{kernel}")),
                    format!("{kernel} × {kernel}"),
                    recipe.edge.kernel == kernel,
                    Some(RecipeEdit::Kernel(kernel).into()),
                ));
            }
            fields = fields.push(kernels.wrap()).push(scalar(
                id("smoothing"),
                "Smoothing radius",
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
        }
        fields = fields
            .push(card_section_divider())
            .push(text("Wand and paint").size(14))
            .push(
                container(
                    checkbox(recipe.connected)
                        .label("Select connected regions")
                        .on_toggle(|v| RecipeEdit::Connected(v).into()),
                )
                .id(id("connected")),
            );
        if recipe.connected {
            let connectivity =
                ASSIST_CONNECTIVITY_VALUES
                    .iter()
                    .fold(row![].spacing(4), |row, &v| {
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
            let mut seeds = row![].spacing(4);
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
            let mut brushes = row![].spacing(4);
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
                .push(connectivity)
                .push(seeds.wrap())
                .push(brushes.wrap())
                .push(scalar(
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
                ))
                .push(
                    container(
                        checkbox(recipe.includeedges)
                            .label("Include the edge boundary")
                            .on_toggle(|v| RecipeEdit::IncludeEdges(v).into()),
                    )
                    .id(id("include-edges")),
                )
                .push(
                    row![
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
                    ]
                    .spacing(4),
                );
            fields = fields.push(text("Click the image to add or subtract a connected area. Color and edges set its boundaries.")
                .size(12).style(crate::fluent_theme::text_secondary));
        }
        let mut morphology = row![].spacing(4);
        for &v in ASSIST_MORPHOLOGY_VALUES {
            morphology = morphology.push(choice(
                id(&format!("morph.{v:?}")),
                format!("{v:?}"),
                recipe.morphology == v,
                Some(RecipeEdit::Morphology(v).into()),
            ));
        }
        fields = fields
            .push(card_section_divider())
            .push(text("Refine selection").size(14))
            .push(morphology.wrap());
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
            container(
                checkbox(self.inverted)
                    .label("Invert selection within the chosen area")
                    .on_toggle(|v| Message::Edit(Change::Invert(v))),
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
