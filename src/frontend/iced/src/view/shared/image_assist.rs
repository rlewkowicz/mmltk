mod spectrum;

use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::Choices;

/// Determines how the next image sample affects selection.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ClickTool {
    /// Leave pointer input available for viewport movement.
    Navigate,
    /// Sample an image color without placing a seed.
    Pick,
    /// Apply a wand operation to a connected component.
    Seed(
        /// Add or subtract the component containing the selected pixel.
        AssistSeedOperation,
    ),
    /// Apply a localized paint operation around the sampled position.
    Brush(
        /// Add or subtract coverage within the brush footprint.
        AssistSeedOperation,
    ),
}

impl Default for ClickTool {
    /// Begin in navigation mode to avoid unintended selection changes.
    fn default() -> Self {
        Self::Navigate
    }
}

/// Describes a color pick or seed at a sampled image position.
pub(crate) struct Click {
    /// Integer content coordinates in image pixels.
    pub(crate) point: (u32, u32),
    /// Requested mask operation, absent for a color pick.
    pub(crate) seed: Option<AssistSeedOperation>,
    /// Connected or painted seed geometry used when an operation is present.
    pub(crate) shape: AssistSeedShape,
}

impl ClickTool {
    /// Report whether the active tool accepts brush strokes.
    pub(crate) fn brush(self) -> bool {
        matches!(self, Self::Brush(_))
    }

    /// Convert a surface sample to integer pixel input, returning no edit during navigation.
    pub(crate) fn interpret(
        self,
        sample: crate::presentation_surface::SurfaceSample,
    ) -> Option<Click> {
        let (seed, shape) = match self {
            Self::Navigate => return None,
            Self::Pick => (None, AssistSeedShape::Connected),
            Self::Seed(op) => (Some(op), AssistSeedShape::Connected),
            Self::Brush(op) => (Some(op), AssistSeedShape::Brush),
        };
        Some(Click {
            point: (sample.content_x as u32, sample.content_y as u32),
            seed,
            shape,
        })
    }
}

/// Remember the incoming slider and report whether it continues the same nonempty adjustment.
pub(crate) fn replace_slider<Key: PartialEq>(
    previous: &mut Option<Key>,
    incoming: Option<Key>,
) -> bool {
    let replace = incoming.is_some() && *previous == incoming;
    *previous = incoming;
    replace
}

/// Enable color selection and replace its reference HSV sample.
pub(crate) fn accept_swatch(recipe: &mut ImageAssistRecipe, color: AnnotationColor) {
    recipe.color.enabled = true;
    recipe.color.swatch = color;
}

/// Stores an edit to apply to the current recipe when a native pick or seed settles.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) enum RecipeEdit {
    /// Toggle the color criterion without losing the current swatch.
    ColorEnabled(
        /// Whether HSV matching participates in selection.
        bool,
    ),
    /// Replace the sampled color and enable color matching.
    PickColor {
        /// Hue in degrees from zero through 360.
        hue: f32,
        /// Saturation of the picked swatch from zero for gray to one for full saturation.
        saturation: f32,
        /// HSV value of the sampled color from zero for black to one at maximum brightness.
        value: f32,
    },
    /// Set symmetric outer HSV tolerances and narrow any larger core distances.
    Fuzziness(
        /// Fraction from zero to one scaled to 180 degrees for hue.
        f32,
    ),
    /// Adjust how strongly eligible seed matches approach full coverage.
    Spread(
        /// Coverage strength from zero for the original match weight to one for solid coverage.
        f32,
    ),
    /// Set the extent of a paint dab.
    BrushRadius(
        /// Brush radius from zero to 128 image pixels.
        u16,
    ),
    /// Adjust the brush's solid center relative to its radius.
    BrushHardness(
        /// Fully covered radius fraction from zero to one before match weighting.
        f32,
    ),
    /// Choose whether selected regions include adjoining boundary pixels.
    IncludeEdges(
        /// Whether to include the detected edge boundary.
        bool,
    ),
    /// Restrict wand fills to enclosed components.
    ClosedOnly(
        /// Whether to reject components touching the active image or region boundary.
        bool,
    ),
    /// Toggle smoothing of mask contours during cleanup.
    SmoothMask(
        /// Whether to apply the contour density filter.
        bool,
    ),
    /// Change the neighborhood used for contour smoothing.
    ContourRadius(
        /// Smoothing radius from one to four pixels.
        u8,
    ),
    /// Select the density required to retain smoothed mask pixels.
    DensityThreshold(
        /// Minimum density fraction from 0.01 through one.
        f32,
    ),
    /// Limit the number of disconnected regions retained during cleanup.
    MaximumIslands(
        /// Island count from one through 256.
        u16,
    ),
    /// Reject disconnected regions smaller than a pixel area.
    MinimumIslandArea(
        /// Minimum retained island size from one to 4096 pixels.
        u32,
    ),
    /// Remove thin mask features before limiting the final band.
    MinimumSegmentWidth(
        /// Minimum width from zero to 128 full-resolution pixels, with values below two skipping
        /// removal.
        u16,
    ),
    /// Retain a limited band along the chosen contour.
    MaximumSegmentWidth(
        /// Maximum width from zero to 128 full-resolution pixels, with zero disabling the limit.
        u16,
    ),
    /// Choose the reference contour for band width.
    WidthFromInside(
        /// Whether to follow inner contours where present, falling back to the outside for solid
        /// islands.
        bool,
    ),
    /// Toggle filtering by island size and count.
    RemoveIslands(
        /// Whether to discard small or excess disconnected components.
        bool,
    ),
    /// Choose whether to close enclosed gaps in the mask.
    FillHoles(
        /// Whether enclosed holes should be filled.
        bool,
    ),
    /// Soften the selection boundary over a pixel neighborhood.
    Feather(
        /// Feather radius from zero to 32 pixels.
        u16,
    ),
    /// Change one swatch coordinate or asymmetric tolerance.
    Tolerance(
        /// Reference color or signed core or outer distance to edit.
        AssistColorMember,
        /// HSV axis receiving the requested value.
        AnnotationColorChannel,
        /// Degrees for hue or a unit fraction for saturation and brightness.
        f32,
    ),
    /// Select the edge detector and repair incompatible kernels and Canny thresholds.
    EdgeAlgorithm(
        /// Requested derivative algorithm or bypass mode.
        AssistEdgeAlgorithm,
    ),
    /// Choose the derivative filter size.
    Kernel(
        /// Kernel width of three pixels, with five also allowed for Sobel.
        u8,
    ),
    /// Set the Gaussian prefilter before edge detection.
    Smoothing(
        /// Prefilter radius from zero to eight pixels.
        u8,
    ),
    /// Close gaps between detected edges.
    GapRadius(
        /// Gap closing radius from zero to eight pixels.
        u8,
    ),
    /// Reverse which side of a binary edge image is fillable.
    FillWhite(
        /// True to fill white areas and stop at black.
        bool,
    ),
    /// Enable or disable fill guided by an existing hint.
    HintFill(
        /// Whether to use the hint when selecting matching regions.
        bool,
    ),
    /// Adjust the accepted color deviation for hint fill.
    HintTolerance(
        /// Color tolerance fraction from zero through one.
        f32,
    ),
    /// Limit how far the hint can expand to nearby pixels.
    HintGrowth(
        /// Growth radius from zero to 64 pixels.
        u16,
    ),
    /// Restrict hint fill to the dominant component.
    HintDominant(
        /// Whether to prefer the matching component with the greatest hint overlap.
        bool,
    ),
    /// Set the lower Canny threshold.
    Low(
        /// Full-contrast step fraction from zero through the upper threshold for Canny.
        f32,
    ),
    /// Set the upper Canny threshold or single Sobel or Scharr threshold.
    High(
        /// Full-contrast step fraction from zero through one, at least the lower threshold for
        /// Canny.
        f32,
    ),
    /// Restrict the selection with wand or paint operations.
    Connected(
        /// Whether seed operations determine the selected region.
        bool,
    ),
    /// Choose which neighboring pixels form a connected component.
    Connectivity(
        /// Four-way or eight-way pixel adjacency.
        AssistConnectivity,
    ),
    /// Select a shape operation, ensuring a positive radius when enabled.
    Morphology(
        /// Requested growth, shrinkage, closing or bypass operation.
        AssistMorphology,
    ),
    /// Change the square neighborhood used for mask morphology.
    Radius(
        /// Radius up to 64 pixels, positive while morphology is enabled.
        u16,
    ),
}

impl RecipeEdit {
    /// Apply this edit in place, reconciling dependent color, kernel, threshold and morphology
    /// settings.
    pub(crate) fn apply(self, recipe: &mut ImageAssistRecipe) {
        match self {
            Self::ColorEnabled(enabled) => recipe.color.enabled = enabled,
            Self::PickColor {
                hue,
                saturation,
                value,
            } => accept_swatch(
                recipe,
                AnnotationColor {
                    hue,
                    saturation,
                    value,
                },
            ),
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

/// Identifies a continuous adjustment across successive value changes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Slider {
    /// Adjust the shared width of the outer color tolerances.
    Fuzziness,
    /// Control solid coverage of matching seed regions.
    Spread,
    /// Resize the painted footprint in image pixels.
    BrushRadius,
    /// Adjust the fraction of the brush with full radial coverage.
    BrushHardness,
    /// Change boundary softening distance in pixels.
    Feather,
    /// Adjust the neighborhood for mask contour smoothing.
    ContourRadius,
    /// Set the smoothed mask density using percentage input.
    DensityThreshold,
    /// Choose how many disconnected regions cleanup may retain.
    MaximumIslands,
    /// Set an area cutoff in mask pixels.
    MinimumIslandArea,
    /// Adjust the full-resolution cutoff for narrow branches.
    MinimumSegmentWidth,
    /// Adjust the full-resolution width of the retained contour band.
    MaximumSegmentWidth,
    /// Target a particular HSV coordinate in the swatch or tolerance editor.
    Tolerance(
        /// Color member distinguishing separate adjustments of the same channel.
        AssistColorMember,
        /// Channel identifying the coordinate within that member.
        AnnotationColorChannel,
    ),
    /// Adjust the Gaussian prefilter radius in pixels.
    Smoothing,
    /// Set edge gap closing distance in pixels.
    GapRadius,
    /// Adjust hint color tolerance in percentage points.
    HintTolerance,
    /// Set the pixel radius for expanding the hint.
    HintGrowth,
    /// Adjust the lower edge detection threshold.
    Low,
    /// Adjust the primary edge detection threshold.
    High,
    /// Set the pixel radius of the selected morphological operation.
    Radius,
    /// Change preview transparency independently of mask cleanup.
    Opacity,
}

/// Separates recipe modifications from inversion and preview visibility.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) enum Change {
    /// Apply a change to the selection recipe.
    Recipe(
        /// Specific field adjustment retained for the owning workflow.
        RecipeEdit,
    ),
    /// Change which side of the criterion is selected.
    Invert(
        /// Whether the resulting selection should be inverted.
        bool,
    ),
    /// Change the visibility of the preview without modifying the mask.
    Opacity(
        /// Preview opacity fraction in the caller's allowed range.
        f32,
    ),
}

impl Change {
    /// Return an adjustment identity for continuous changes only.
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

/// Describes user input shared by the image assistance editors.
#[derive(Debug, Clone)]
pub(crate) enum Message {
    /// Expand or collapse the detailed HSV controls.
    AdvancedColor(
        /// Whether individual color tolerances should be exposed.
        bool,
    ),
    /// Send a selection or preview adjustment to the owner.
    Edit(
        /// Recipe, inversion or opacity change to apply.
        Change,
    ),
    /// End the current continuous adjustment.
    Finish,
    /// Choose the interpretation of subsequent image presses.
    ClickTool(
        /// Navigation, sampling, wand or brush tool to arm.
        ClickTool,
    ),
    /// Request removal of the last seed operation.
    Undo,
    /// Request restoration of a previously undone seed.
    Redo,
}

impl From<RecipeEdit> for Message {
    /// Wrap a recipe modification for delivery through the shared editor.
    fn from(edit: RecipeEdit) -> Self {
        Self::Edit(Change::Recipe(edit))
    }
}

/// Specifies how a companion HSV distance limits an editable channel.
#[derive(Clone, Copy)]
enum OppositeBound {
    /// Use only native channel bounds for the swatch.
    Unbounded,
    /// Constrain an outer distance to be at least its core.
    Lower(
        /// Matching signed core member that supplies the lower limit.
        AssistColorMember,
    ),
    /// Constrain a core distance to stay inside its outer tolerance.
    Upper(
        /// Matching signed outer member that supplies the upper limit.
        AssistColorMember,
    ),
}

/// Pairs a color member with its per-channel ordering rule.
struct ToleranceRow {
    /// Swatch or tolerance member represented by this row.
    member: AssistColorMember,
    /// Partner used to keep core and outer distances ordered.
    opposite: OppositeBound,
}

impl ToleranceRow {
    /// Enumerate signed tolerance pairs in generated order, excluding the swatch.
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

    /// Resolve inclusive channel bounds using the current corresponding core or outer value.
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

/// Specifies available interaction callbacks for reusable scalar controls.
pub(crate) struct ScalarActions {
    /// Whether releasing the control emits a completion action.
    pub(crate) finish: bool,
}

impl crate::studio::Global for ScalarActions {}

/// Presents integer values to a scalar control with whole-number increments.
#[derive(Clone, Copy)]
pub(crate) struct Whole {
    /// Current nonnegative integer shown by the control.
    pub(crate) value: u32,
    /// Inclusive lower integer bound.
    pub(crate) minimum: u32,
    /// Inclusive upper integer bound.
    pub(crate) maximum: u32,
    /// Amount added or removed per integer increment.
    pub(crate) step: u32,
}

/// Describes slider bounds, precision and optional recipe routing.
#[derive(Clone, Copy)]
pub(crate) struct Scale {
    /// Adjustment identity, absent for standalone controls.
    pub(crate) target: ScaleTarget,
    /// Current number in the control's displayed units.
    pub(crate) current: f32,
    /// Lowest value offered by the slider.
    pub(crate) minimum: f32,
    /// Highest value offered by the slider.
    pub(crate) maximum: f32,
    /// Increment in the same units as the displayed value.
    pub(crate) step: f32,
    /// Integer projection present for increments of at least one.
    pub(crate) whole: Option<Whole>,
}

impl Scale {
    /// Store the inclusive range and derive an unsigned integer control for steps of one or
    /// greater.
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

/// Return the inclusive native range, panicking if either bound is absent.
pub(crate) fn bounds(constraint: SettingsLeafConstraint) -> std::ops::RangeInclusive<f32> {
    constraint.minimum.expect("native lower bound") as f32
        ..=constraint.maximum.expect("native upper bound") as f32
}

/// Provides a workflow's recipe and interaction state to the shared editor.
pub(crate) struct Editor<'a> {
    /// Whether detailed asymmetric HSV controls are expanded.
    pub advanced_color: bool,
    /// Prefix used to distinguish controls belonging to this editor.
    pub id: String,
    /// Selection recipe borrowed for control projection.
    pub recipe: &'a ImageAssistRecipe,
    /// Whether the displayed color support is complemented.
    pub inverted: bool,
    /// Whether the editor describes matching pixels as suppressed.
    pub suppress: bool,
    /// Current preview opacity as a fraction.
    pub opacity: f32,
    /// Native limits for the caller's preview opacity field.
    pub opacity_bounds: SettingsLeafConstraint,
    /// Whether the shared panel provides an opacity adjustment.
    pub opacity_enabled: bool,
    /// Current pointer interpretation for the image.
    pub tool: ClickTool,
    /// Whether the owner can accept a pixel interaction.
    pub can_click: bool,
    /// Whether a previously undone seed can be restored.
    pub can_redo: bool,
}

impl Slider {
    /// Build a native-range control with hundredth increments for fractions and unit increments
    /// otherwise.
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

    /// Convert a fractional setting and its limits to whole percentage points.
    fn percent(self, value: f32, limits: SettingsLeafConstraint) -> Scale {
        let (minimum, maximum) = bounds(limits).into_inner();
        Scale::new(
            Some(self),
            value * 100.0,
            minimum * 100.0..=maximum * 100.0,
            1.0,
        )
    }

    /// Translate displayed values back to typed edits, including percentage and integer
    /// conversions.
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

/// Enumerates advanced color tolerances for one selection.
pub(crate) struct Tolerances<'a>(
    /// Borrowed HSV selection supplying current values and partner bounds.
    &'a AssistColorSelection,
);

/// Presents the three channels of a swatch or tolerance member.
pub(crate) struct ToleranceGroup<'a> {
    /// Color member whose channels appear together.
    pub(crate) member: AssistColorMember,
    /// Rule linking each coordinate to its permitted opposite bound.
    range: ToleranceRow,
    /// Borrowed selection supplying the member's current channel values.
    selection: &'a AssistColorSelection,
}

impl Tolerances<'_> {
    /// Pair each asymmetric tolerance row with the underlying selection.
    pub(crate) fn iter(&self) -> impl Iterator<Item = ToleranceGroup<'_>> {
        ToleranceRow::rows().map(|range| ToleranceGroup {
            member: range.member,
            range,
            selection: self.0,
        })
    }
}

/// Associates an HSV coordinate with its constrained control.
pub(crate) struct Channel {
    /// Coordinate identifying the units and adjustment step.
    pub(crate) kind: AnnotationColorChannel,
    /// Current value and ordered bounds for this channel.
    pub(crate) scale: Scale,
}

impl ToleranceGroup<'_> {
    /// Yield channel adjustments, rounding only the editable swatch readout and preserving full
    /// native precision.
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

/// Combines the recipe controls, spectrum and permitted seed actions for rendering.
pub(crate) struct ImageAssist<'a> {
    /// Workflow-provided editor state and borrowed recipe.
    pub(crate) editor: Editor<'a>,
    /// Display color derived from the HSV reference sample.
    pub(crate) swatch: iced::Color,
    /// Wrapped hue interval caption accounting for inversion and achromatic samples.
    pub(crate) hue_range: String,
    /// HSV controls for editing the reference color.
    pub(crate) sample: ToleranceGroup<'a>,
    /// Ordered core and outer channel controls.
    pub(crate) tolerances: Tolerances<'a>,
    /// Available edge detectors with the active algorithm marked.
    pub(crate) algorithms: Choices<AssistEdgeAlgorithm>,
    /// Kernel options permitted by the selected edge algorithm.
    pub(crate) kernels: Choices<u8>,
    /// Neighborhood choices for connected component selection.
    pub(crate) connectivity: Choices<AssistConnectivity>,
    /// Wand operations marked by the current connected seed tool.
    pub(crate) seeds: Choices<AssistSeedOperation>,
    /// Paint operations marked by the current brush tool.
    pub(crate) brushes: Choices<AssistSeedOperation>,
    /// Shape operations marked with the recipe's current choice.
    pub(crate) morphology: Choices<AssistMorphology>,
    /// Whether a pixel click, seed capacity and active color or edge criterion permit a wand
    /// operation.
    pub(crate) can_seed: bool,
    /// Whether image input is available and the seed list has room for paint.
    pub(crate) can_brush: bool,
    /// Whether the current recipe has a seed to undo.
    pub(crate) undo: bool,
    /// Whether the owner reports an available redo operation.
    pub(crate) redo: bool,
    /// Simplified color width initialized from the positive outer brightness tolerance.
    pub(crate) fuzziness: Scale,
    /// Gaussian prefilter radius control in pixels.
    pub(crate) smoothing: Scale,
    /// Lower Canny threshold limited by the upper threshold.
    pub(crate) low: Scale,
    /// Upper threshold constrained by the lower bound when using Canny.
    pub(crate) high: Scale,
    /// Edge gap closing radius control in pixels.
    pub(crate) gap: Scale,
    /// Hint color distance shown as a percentage.
    pub(crate) hint_tolerance: Scale,
    /// Hint expansion radius control in pixels.
    pub(crate) hint_growth: Scale,
    /// Coverage adjustment for wand and paint selections.
    pub(crate) spread: Scale,
    /// Paint footprint radius control in pixels.
    pub(crate) brush_radius: Scale,
    /// Fractional hardness control for the brush interior.
    pub(crate) brush_hardness: Scale,
    /// Neighborhood radius in pixels for smoothing mask contours.
    pub(crate) contour_radius: Scale,
    /// Minimum smoothed mask density shown as a percentage.
    pub(crate) density: Scale,
    /// Maximum number of islands retained by cleanup.
    pub(crate) maximum_islands: Scale,
    /// Minimum component area control in mask pixels.
    pub(crate) minimum_island_area: Scale,
    /// Thin feature removal threshold in full-resolution pixels.
    pub(crate) minimum_segment_width: Scale,
    /// Contour band width limit in full-resolution pixels.
    pub(crate) maximum_segment_width: Scale,
    /// Morphology control offering radii of at least one pixel.
    pub(crate) radius: Scale,
    /// Softening distance control for the mask boundary in pixels.
    pub(crate) feather: Scale,
    /// Preview opacity control with workflow-specific limits.
    pub(crate) opacity: Scale,
}

impl crate::studio::Global for ImageAssist<'_> {}

impl<'a> Editor<'a> {
    /// Render constrained assistance controls and map scalar, tool and spectrum input to shared
    /// editor messages.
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
        Layout, layout,
        widget::{self, Operation},
    };
    use iced::{Event, keyboard, mouse, touch};
    let renderer = crate::test_support::widgets::renderer();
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
                &mut crate::test_support::widgets::shell(&mut messages),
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
    fn slider_replacement_tracks_each_member_channel_and_explicit_barrier() {
        let mut last = None;
        let hue = |member| Some(Slider::Tolerance(member, AnnotationColorChannel::Hue));
        for (key, expected) in [
            (hue(AssistColorMember::CoreMinus), false),
            (hue(AssistColorMember::CoreMinus), true),
            (hue(AssistColorMember::OuterMinus), false),
            (None, false),
            (hue(AssistColorMember::OuterMinus), false),
            (Some(Slider::Opacity), false),
            (Some(Slider::Opacity), true),
            (None, false),
            (None, false),
        ] {
            assert_eq!(replace_slider(&mut last, key), expected);
            assert_eq!(last, key);
        }
    }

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
