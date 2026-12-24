mod spectrum;

use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::Choices;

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
    PickColor {
        hue: f32,
        saturation: f32,
        value: f32,
    },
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
    MinimumSegmentWidth(u16),
    MaximumSegmentWidth(u16),
    WidthFromInside(bool),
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
            Self::PickColor {
                hue,
                saturation,
                value,
            } => {
                recipe.color.enabled = true;
                recipe.color.swatch = AnnotationColor {
                    hue,
                    saturation,
                    value,
                };
            }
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
            Self::MinimumSegmentWidth(value) => recipe.minimumsegmentwidth = value,
            Self::MaximumSegmentWidth(value) => recipe.maximumsegmentwidth = value,
            Self::WidthFromInside(value) => recipe.widthfrominside = value,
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
    MinimumSegmentWidth,
    MaximumSegmentWidth,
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
            Self::Recipe(RecipeEdit::MinimumSegmentWidth(_)) => Some(Slider::MinimumSegmentWidth),
            Self::Recipe(RecipeEdit::MaximumSegmentWidth(_)) => Some(Slider::MaximumSegmentWidth),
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
    Unbounded,
    Lower(AssistColorMember),
    Upper(AssistColorMember),
}

struct ToleranceRow {
    member: AssistColorMember,
    opposite: OppositeBound,
}

impl ToleranceRow {
    fn rows() -> impl Iterator<Item = Self> {
        use AssistColorMember::*;
        AssistColorMember::ALL.iter().filter_map(|&member| {
            let opposite = match member {
                Swatch => return None,
                CoreMinus => OppositeBound::Upper(OuterMinus),
                CorePlus => OppositeBound::Upper(OuterPlus),
                OuterMinus => OppositeBound::Lower(CoreMinus),
                OuterPlus => OppositeBound::Lower(CorePlus),
            };
            Some(Self { member, opposite })
        })
    }

    fn range(
        &self,
        selection: &AssistColorSelection,
        channel: AnnotationColorChannel,
    ) -> std::ops::RangeInclusive<f32> {
        let native = bounds(channel.constraint());
        match self.opposite {
            OppositeBound::Unbounded => native,
            OppositeBound::Lower(core) => *channel.get(core.get(selection))..=*native.end(),
            OppositeBound::Upper(outer) => *native.start()..=*channel.get(outer.get(selection)),
        }
    }
}

/// Standalone scales send their value to the caller. In the shared editor,
/// the same controls retain the precise recipe slider through release.
pub(crate) type ScaleTarget = Option<Slider>;

pub(crate) struct ScalarActions {
    pub(crate) finish: bool,
}

impl crate::studio::Global for ScalarActions {}

#[derive(Clone, Copy)]
pub(crate) struct Whole {
    pub(crate) value: u32,
    pub(crate) minimum: u32,
    pub(crate) maximum: u32,
    pub(crate) step: u32,
}

#[derive(Clone, Copy)]
pub(crate) struct Scale {
    pub(crate) target: ScaleTarget,
    pub(crate) current: f32,
    pub(crate) minimum: f32,
    pub(crate) maximum: f32,
    pub(crate) step: f32,
    pub(crate) whole: Option<Whole>,
}

impl Scale {
    pub(crate) fn new(
        target: ScaleTarget,
        current: f32,
        bounds: std::ops::RangeInclusive<f32>,
        step: f32,
    ) -> Self {
        let (minimum, maximum) = bounds.into_inner();
        let whole = (step >= 1.0).then(|| Whole {
            value: current as u32,
            minimum: minimum as u32,
            maximum: maximum as u32,
            step: step as u32,
        });
        Self {
            target,
            current,
            minimum,
            maximum,
            step,
            whole,
        }
    }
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
    pub suppress: bool,
    pub opacity: f32,
    pub opacity_bounds: SettingsLeafConstraint,
    pub opacity_enabled: bool,
    pub tool: ClickTool,
    pub can_click: bool,
    pub can_redo: bool,
}

impl Slider {
    fn scale(self, value: impl Into<f32>, limits: SettingsLeafConstraint) -> Scale {
        let step = match self {
            Self::Spread
            | Self::Fuzziness
            | Self::BrushHardness
            | Self::High
            | Self::Low
            | Self::Opacity => 0.01,
            _ => 1.0,
        };
        Scale::new(Some(self), value.into(), bounds(limits), step)
    }

    fn percent(self, value: f32, limits: SettingsLeafConstraint) -> Scale {
        let (minimum, maximum) = bounds(limits).into_inner();
        Scale::new(
            Some(self),
            value * 100.0,
            minimum * 100.0..=maximum * 100.0,
            1.0,
        )
    }

    fn change(self, value: f32) -> Message {
        match self {
            Self::Fuzziness => RecipeEdit::Fuzziness(value),
            Self::Spread => RecipeEdit::Spread(value),
            Self::BrushRadius => RecipeEdit::BrushRadius(value as u16),
            Self::BrushHardness => RecipeEdit::BrushHardness(value),
            Self::Feather => RecipeEdit::Feather(value as u16),
            Self::ContourRadius => RecipeEdit::ContourRadius(value as u8),
            Self::DensityThreshold => RecipeEdit::DensityThreshold(value / 100.0),
            Self::MaximumIslands => RecipeEdit::MaximumIslands(value as u16),
            Self::MinimumIslandArea => RecipeEdit::MinimumIslandArea(value as u32),
            Self::MinimumSegmentWidth => RecipeEdit::MinimumSegmentWidth(value as u16),
            Self::MaximumSegmentWidth => RecipeEdit::MaximumSegmentWidth(value as u16),
            Self::Tolerance(member, channel) => RecipeEdit::Tolerance(member, channel, value),
            Self::Smoothing => RecipeEdit::Smoothing(value as u8),
            Self::GapRadius => RecipeEdit::GapRadius(value as u8),
            Self::HintTolerance => RecipeEdit::HintTolerance(value / 100.0),
            Self::HintGrowth => RecipeEdit::HintGrowth(value as u16),
            Self::Low => RecipeEdit::Low(value),
            Self::High => RecipeEdit::High(value),
            Self::Radius => RecipeEdit::Radius(value as u16),
            Self::Opacity => return Message::Edit(Change::Opacity(value)),
        }
        .into()
    }
}

pub(crate) struct Tolerances<'a>(&'a AssistColorSelection);

pub(crate) struct ToleranceGroup<'a> {
    pub(crate) member: AssistColorMember,
    range: ToleranceRow,
    selection: &'a AssistColorSelection,
}

impl Tolerances<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = ToleranceGroup<'_>> {
        ToleranceRow::rows().map(|range| ToleranceGroup {
            member: range.member,
            range,
            selection: self.0,
        })
    }
}

pub(crate) struct Channel {
    pub(crate) kind: AnnotationColorChannel,
    pub(crate) scale: Scale,
}

impl ToleranceGroup<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Channel> {
        AnnotationColorChannel::ALL.iter().map(|&kind| {
            let step = match kind {
                AnnotationColorChannel::Hue => 1.0,
                AnnotationColorChannel::Saturation | AnnotationColorChannel::Value => 0.01,
            };
            // Keep native picks at full precision. Only the small editable
            // readout rounds the value, just like the hue interval label.
            let mut current = *kind.get(self.member.get(self.selection));
            if self.member == AssistColorMember::Swatch {
                let factor = if kind == AnnotationColorChannel::Hue {
                    10.0
                } else {
                    100.0
                };
                current = (current * factor).round() / factor;
            }
            let scale = Scale::new(
                Some(Slider::Tolerance(self.member, kind)),
                current,
                self.range.range(self.selection, kind),
                step,
            );
            Channel { kind, scale }
        })
    }
}

pub(crate) struct ImageAssist<'a> {
    pub(crate) editor: Editor<'a>,
    pub(crate) swatch: iced::Color,
    pub(crate) hue_range: String,
    pub(crate) sample: ToleranceGroup<'a>,
    pub(crate) tolerances: Tolerances<'a>,
    pub(crate) algorithms: Choices<AssistEdgeAlgorithm>,
    pub(crate) kernels: Choices<u8>,
    pub(crate) connectivity: Choices<AssistConnectivity>,
    pub(crate) seeds: Choices<AssistSeedOperation>,
    pub(crate) brushes: Choices<AssistSeedOperation>,
    pub(crate) morphology: Choices<AssistMorphology>,
    pub(crate) can_seed: bool,
    pub(crate) can_brush: bool,
    pub(crate) undo: bool,
    pub(crate) redo: bool,
    pub(crate) fuzziness: Scale,
    pub(crate) smoothing: Scale,
    pub(crate) low: Scale,
    pub(crate) high: Scale,
    pub(crate) gap: Scale,
    pub(crate) hint_tolerance: Scale,
    pub(crate) hint_growth: Scale,
    pub(crate) spread: Scale,
    pub(crate) brush_radius: Scale,
    pub(crate) brush_hardness: Scale,
    pub(crate) contour_radius: Scale,
    pub(crate) density: Scale,
    pub(crate) maximum_islands: Scale,
    pub(crate) minimum_island_area: Scale,
    pub(crate) minimum_segment_width: Scale,
    pub(crate) maximum_segment_width: Scale,
    pub(crate) radius: Scale,
    pub(crate) feather: Scale,
    pub(crate) opacity: Scale,
}

impl crate::studio::Global for ImageAssist<'_> {}

impl<'a> Editor<'a> {
    pub fn view(self) -> Element<'static, Message> {
        use crate::studio::image_assist::{self, Action};
        let recipe = self.recipe;
        let edge = &recipe.edge;
        let (seed, brush) = match self.tool {
            ClickTool::Seed(operation) => (Some(operation), None),
            ClickTool::Brush(operation) => (None, Some(operation)),
            ClickTool::Navigate | ClickTool::Pick => (None, None),
        };
        let can_brush = self.can_click
            && recipe.seeds.len() < constraint_imageassistrecipeseeds().maximum_items;
        let mut high = bounds(constraint_assistedgeselectionhigh());
        if edge.algorithm == AssistEdgeAlgorithm::Canny {
            high = edge.low..=*high.end();
        }
        let low = *bounds(constraint_assistedgeselectionlow()).start()..=edge.high;
        let radius = 1.0..=*bounds(constraint_imageassistreciperadius()).end();
        let controls = ImageAssist {
            swatch: crate::presentation_surface::labels::class_color(&recipe.color.swatch),
            hue_range: spectrum::hue_range(&recipe.color, self.inverted),
            sample: ToleranceGroup {
                member: AssistColorMember::Swatch,
                range: ToleranceRow {
                    member: AssistColorMember::Swatch,
                    opposite: OppositeBound::Unbounded,
                },
                selection: &recipe.color,
            },
            tolerances: Tolerances(&recipe.color),
            algorithms: Choices::new(ASSIST_EDGE_ALGORITHM_VALUES, Some(edge.algorithm)),
            kernels: Choices::new(assist_edge_kernels(edge.algorithm), Some(edge.kernel)),
            connectivity: Choices::new(ASSIST_CONNECTIVITY_VALUES, Some(recipe.connectivity)),
            seeds: Choices::new(ASSIST_SEED_OPERATION_VALUES, seed),
            brushes: Choices::new(ASSIST_SEED_OPERATION_VALUES, brush),
            morphology: Choices::new(ASSIST_MORPHOLOGY_VALUES, Some(recipe.morphology)),
            can_brush,
            can_seed: can_brush
                && (recipe.color.enabled || edge.algorithm != AssistEdgeAlgorithm::Bypass),
            undo: !recipe.seeds.is_empty(),
            redo: self.can_redo,
            fuzziness: Slider::Fuzziness.scale(
                recipe.color.outerplus.value,
                constraint_imageassistrecipespread(),
            ),
            smoothing: Slider::Smoothing
                .scale(edge.smoothing, constraint_assistedgeselectionsmoothing()),
            low: Scale::new(Some(Slider::Low), edge.low, low, 0.01),
            high: Scale::new(Some(Slider::High), edge.high, high, 0.01),
            gap: Slider::GapRadius.scale(edge.gapradius, constraint_assistedgeselectiongapradius()),
            hint_tolerance: Slider::HintTolerance.percent(
                recipe.hint.colortolerance,
                constraint_assisthintfillcolortolerance(),
            ),
            hint_growth: Slider::HintGrowth
                .scale(recipe.hint.growth, constraint_assisthintfillgrowth()),
            spread: Slider::Spread.scale(recipe.spread, constraint_imageassistrecipespread()),
            brush_radius: Slider::BrushRadius.scale(
                recipe.brushradius,
                constraint_imageassistrecipebrushradius(),
            ),
            brush_hardness: Slider::BrushHardness.scale(
                recipe.brushhardness,
                constraint_imageassistrecipebrushhardness(),
            ),
            contour_radius: Slider::ContourRadius.scale(
                recipe.contourradius,
                constraint_imageassistrecipecontourradius(),
            ),
            density: Slider::DensityThreshold.percent(
                recipe.densitythreshold,
                constraint_imageassistrecipedensitythreshold(),
            ),
            maximum_islands: Slider::MaximumIslands.scale(
                recipe.maximumislands,
                constraint_imageassistrecipemaximumislands(),
            ),
            minimum_island_area: Slider::MinimumIslandArea.scale(
                recipe.minimumislandarea as f32,
                constraint_imageassistrecipeminimumislandarea(),
            ),
            minimum_segment_width: Slider::MinimumSegmentWidth.scale(
                recipe.minimumsegmentwidth,
                constraint_imageassistrecipeminimumsegmentwidth(),
            ),
            maximum_segment_width: Slider::MaximumSegmentWidth.scale(
                recipe.maximumsegmentwidth,
                constraint_imageassistrecipemaximumsegmentwidth(),
            ),
            radius: Scale::new(Some(Slider::Radius), f32::from(recipe.radius), radius, 1.0),
            feather: Slider::Feather.scale(recipe.feather, constraint_imageassistrecipefeather()),
            opacity: Slider::Opacity.scale(self.opacity, self.opacity_bounds),
            editor: self,
        };
        image_assist::view(
            &image_assist::State::default(),
            &controls,
            &ScalarActions { finish: true },
            spectrum::view(&controls.editor),
        )
        .map(|action| match action {
            Action::ActionsInteger(target, value) => target
                .expect("bound image-assist scale")
                .change(value as f32),
            Action::ActionsChange(target, value) => {
                target.expect("bound image-assist scale").change(value)
            }
            Action::ActionsFinish => Message::Finish,
            Action::AssistRecipe(edit) => edit.into(),
            Action::AssistInvert(value) => Message::Edit(Change::Invert(value)),
            Action::AssistTool(tool) => Message::ClickTool(tool),
            Action::AssistExpand(value) => Message::AdvancedColor(value),
            Action::AssistUndo => Message::Undo,
            Action::AssistRedo => Message::Redo,
        })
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
        for (row, (member, lower, upper)) in ToleranceRow::rows().zip([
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
        let mut expected = recipe.clone();
        expected.color.enabled = true;
        expected.color.swatch = color(195.0, 0.5, 1.0);
        RecipeEdit::PickColor {
            hue: 195.0,
            saturation: 0.5,
            value: 1.0,
        }
        .apply(&mut recipe);
        assert_eq!(recipe, expected);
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
