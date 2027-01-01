//! Checked values are shared by the static cascade and installed layouts.
//! Only the static compiler can change widget type, motion or authorization.
use super::sheet::{Rule, Sheet, fraction, length, percentage, rgba};
use super::syntax::{Result, Span};

/// Select a font by its role in the active typography settings.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
#[allow(dead_code)]
pub enum FontRole {
    /// Default family for primary content.
    #[default]
    Primary,
    /// Alternate family for supporting text.
    Secondary,
    /// Fixed-width family for aligned values and code.
    Mono,
    /// Serif treatment for text requiring that family.
    Serif,
    /// Family selected for interactive controls.
    Control,
}

/// Choose a preset elevation treatment.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
#[allow(dead_code)]
pub enum Shadow {
    /// Draw the surface without an elevation shadow.
    #[default]
    None,
    /// Use the lighter shadow preset for low elevation.
    Small,
    /// Use the more pronounced shadow preset for raised content.
    Medium,
}

/// Select the layout behavior applied when arranging an element.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Display {
    /// Remove an eligible element from visible layout.
    None,
    /// Place the box in normal block flow.
    Block,
    /// Flow the content alongside neighboring inline items.
    Inline,
    /// Keep a self-contained box within an inline run.
    InlineBlock,
    /// Participate inline while arranging descendants as flexible items.
    InlineFlex,
    /// Arrange children along the configured flexible axis.
    Flex,
    /// Place children in row and column tracks.
    Grid,
}

/// Select a theme role or explicit color for painting.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub enum Ink {
    /// Lower-emphasis foreground for secondary content.
    Secondary,
    /// Standard surface treatment behind content.
    Surface,
    /// Positive status or confirmation color.
    Success,
    /// Caution status requiring attention.
    Warning,
    /// Primary highlight or accent treatment.
    Primary,
    /// Destructive action or error indication.
    Danger,
    /// Background associated with grouped card content.
    Card,
    /// Surface behind a card's heading area.
    CardHeader,
    /// Inner treatment for the nested card header.
    CardHeaderInner,
    /// Raised surface used for modal content.
    Modal,
    /// Color associated with the navigation area.
    Navigation,
    /// Base treatment for the outer application shell.
    Shell,
    /// Surface behind the general application header.
    Header,
    /// Overlay behind foreground content.
    Backdrop,
    /// Surface used for a side panel.
    Sidebar,
    /// Background role for the main work area.
    Workspace,
    /// Header treatment specific to the workspace.
    WorkspaceHeader,
    /// Heading area within a side panel.
    SidebarHeader,
    /// Paint without a visible color contribution.
    Transparent,
    /// Resolve color from the surrounding context by default.
    #[default]
    Inherit,
    /// Select explicit byte colors independently for light and dark themes.
    Rgba(
        /// Red, green, blue and alpha channels used in light mode.
        [u8; 4],
        /// Red, green, blue and alpha channels used in dark mode.
        [u8; 4],
    ),
    // Supplied only by the renderer, data bindings and animation sampling.
    /// Use the renderer’s normal theme text color for canvas content.
    CanvasText,
    /// Carry a floating-point color supplied at runtime or by animation sampling.
    Color(
        /// Runtime red, green, blue and alpha components in that order.
        [f32; 4],
    ),
}

/// Resolve a shared semantic color or decode the two theme-specific color literals.
pub fn ink(light: &str, dark: &str, at: &Span) -> Result<Ink> {
    if light == dark {
        match light {
            "secondary" => return Ok(Ink::Secondary),
            "surface" => return Ok(Ink::Surface),
            "success" => return Ok(Ink::Success),
            "warning" => return Ok(Ink::Warning),
            "primary" => return Ok(Ink::Primary),
            "danger" => return Ok(Ink::Danger),
            "card" => return Ok(Ink::Card),
            "card-header" => return Ok(Ink::CardHeader),
            "card-header-inner" => return Ok(Ink::CardHeaderInner),
            "modal" => return Ok(Ink::Modal),
            "navigation" => return Ok(Ink::Navigation),
            "shell" => return Ok(Ink::Shell),
            "header" => return Ok(Ink::Header),
            "backdrop" => return Ok(Ink::Backdrop),
            "sidebar" => return Ok(Ink::Sidebar),
            "workspace" => return Ok(Ink::Workspace),
            "workspace-header" => return Ok(Ink::WorkspaceHeader),
            "sidebar-header" => return Ok(Ink::SidebarHeader),
            "transparent" => return Ok(Ink::Transparent),
            "inherit" => return Ok(Ink::Inherit),
            _ => {}
        }
    }
    Ok(Ink::Rgba(rgba(light, at)?, rgba(dark, at)?))
}

/// Describe how an axis obtains its extent during measurement.
#[derive(Clone, Copy, Debug)]
pub enum Size {
    /// Occupy the available extent on this axis.
    Fill,
    /// Size this axis to the measured content.
    Shrink,
    /// Use an explicit logical pixel extent.
    Fixed(
        /// Nonnegative length of the axis in pixels.
        f32,
    ),
    /// Take a weighted share of the available fill space.
    Portion(
        /// Positive integer weight from 1 through 65535 among siblings sharing available space.
        u16,
    ),
    /// Scale the available extent by a normalized percentage.
    Ratio(
        /// Fraction of a definite containing size from zero up to one. A full 100 percent compiles
        /// to fill.
        f32,
    ),
}

impl Size {
    /// Return the percentage ratio or zero for other sizing modes.
    pub fn fraction(self) -> f32 {
        match self {
            Self::Ratio(n) => n,
            _ => 0.,
        }
    }
}

/// Choose the starting size before distributing flexible space.
#[derive(Debug, Clone, Copy)]
pub enum FlexBasis {
    /// Use the fitted content size as the basis.
    Fit,
    /// Begin distribution from a fixed length.
    Fixed(
        /// Initial main-axis extent in logical pixels.
        f32,
    ),
}

/// Specify how content beyond an axis boundary is handled.
#[derive(Debug, Clone, Copy)]
pub enum Overflow {
    /// Expose excess content through a scrolling viewport.
    Scroll,
    /// Hide content extending past the boundary.
    Hidden,
    /// Clip painting to the permitted extent.
    Clip,
    /// Allow overflow to remain visible.
    Visible,
}

/// Only these changes may be applied at draw time.
#[derive(Debug, Clone, Copy)]
pub enum PaintChange {
    /// Change the foreground without remeasuring the element.
    Color(
        /// Color role or explicit tint applied to foreground content.
        Ink,
    ),
    /// Change the fill behind the content at draw time.
    Background(
        /// Color applied to the element's background.
        Ink,
    ),
    /// Change the visible outline while retaining its thickness.
    BorderColor(
        /// Color selected for the existing border.
        Ink,
    ),
    /// Adjust opacity without changing the layout box.
    Opacity(
        /// Normalized opacity factor for the affected paint.
        f32,
    ),
}

/// Represent a validated layout or appearance assignment in cascade order.
#[derive(Debug, Clone, Copy)]
pub enum Change {
    /// Set the box's flow and child layout behavior.
    Display(
        /// Display strategy chosen by the declaration.
        Display,
    ),
    /// Choose how declared dimensions account for the surrounding box.
    BorderBox(
        /// True when sizing uses the border box.
        bool,
    ),
    /// Set the main direction of a flexible layout.
    Horizontal(
        /// True for a horizontal row and false for a column.
        bool,
    ),
    /// Permit or suppress formation of additional flex lines.
    Wrap(
        /// Enable wrapping when the available main-axis space is exhausted.
        bool,
    ),
    /// Set the relative claim on positive free space.
    Grow(
        /// Nonnegative growth factor applied during flex distribution.
        f32,
    ),
    /// Set how an item contributes to absorbing a space deficit.
    Shrink(
        /// Nonnegative weight used when shrinking flexible items.
        f32,
    ),
    /// Choose the initial main-axis size used by flex layout.
    Basis(
        /// Content-based or fixed starting extent for this item.
        FlexBasis,
    ),
    /// Choose cross-axis alignment for children in the container.
    Align {
        /// Center each child on the cross axis.
        center: bool,
        /// Align children against the trailing cross-axis edge.
        end: bool,
        /// Expand eligible items to the available cross-axis extent.
        stretch: bool,
        /// Align text-bearing children by their baselines.
        baseline: bool,
    },
    /// Distribute remaining space along the main axis.
    Justify {
        /// Center the group within available main-axis space.
        center: bool,
        /// Place the group at the trailing main-axis edge.
        end: bool,
        /// Distribute spare space between adjacent items.
        between: bool,
    },
    /// Choose horizontal alignment of text within its box.
    TextAlign {
        /// Center each line of text.
        center: bool,
        /// Align lines with the trailing edge.
        end: bool,
    },
    /// Assign the preferred horizontal size.
    Width(
        /// Sizing rule applied to the width.
        Size,
    ),
    /// Assign the preferred vertical size.
    Height(
        /// Sizing rule applied to the height.
        Size,
    ),
    /// Constrain the lower bound on horizontal size.
    MinWidth(
        /// Minimum permitted width in logical pixels.
        f32,
    ),
    /// Constrain the lower bound on vertical size.
    MinHeight(
        /// Minimum permitted height in logical pixels.
        f32,
    ),
    /// Cap the horizontal extent of the box.
    MaxWidth(
        /// Maximum permitted width in logical pixels.
        f32,
    ),
    /// Cap the vertical extent of the box.
    MaxHeight(
        /// Maximum permitted height in logical pixels.
        f32,
    ),
    /// Set exterior spacing on a single side of the box.
    Margin(
        /// Side index in top, right, bottom, left order.
        usize,
        /// Outer spacing in logical pixels.
        f32,
    ),
    /// Set interior spacing between an edge and its contents.
    Padding(
        /// Padding edge numbered clockwise starting at the top.
        usize,
        /// Inner spacing in logical pixels.
        f32,
    ),
    /// Set spacing between children, optionally differentiating rows and columns.
    Gap {
        /// Shared inter-item spacing in logical pixels.
        gap: f32,
        /// Optional vertical spacing override between rows.
        row_gap: Option<f32>,
        /// Optional horizontal spacing override between columns.
        column_gap: Option<f32>,
    },
    /// Update vertical track spacing independently.
    RowGap(
        /// Distance in pixels between adjacent rows.
        f32,
    ),
    /// Update horizontal track spacing independently.
    ColumnGap(
        /// Distance in pixels between adjacent columns.
        f32,
    ),
    /// Set the thickness of the scrollbar.
    ScrollWidth(
        /// Scrollbar width in logical pixels.
        f32,
    ),
    /// Control the space separating the scrollbar from the content.
    ScrollSpacing(
        /// Clearance beside the scrollbar in logical pixels.
        f32,
    ),
    /// Change overflow behavior along the horizontal axis.
    OverflowX(
        /// Policy for content exceeding the available width.
        Overflow,
    ),
    /// Change overflow behavior along the vertical axis.
    OverflowY(
        /// Policy for content exceeding the available height.
        Overflow,
    ),
    /// Specify equal grid columns or automatically fit tracks above a minimum.
    Columns {
        /// One to 32 equal tracks, with at least two under a container condition. Automatic fill
        /// starts at one.
        count: usize,
        /// Minimum track width of at least one logical pixel for automatic fill, or zero for a
        /// fixed count.
        minimum: f32,
        /// Container width threshold in pixels, or zero without a conditional rule.
        breakpoint: f32,
    },
    /// Select automatic row sizing or equal fractional grid rows.
    EqualRows(
        /// Absent for auto. True selects equal rows with a zero minimum and false selects ordinary
        /// fractional rows.
        Option<bool>,
    ),
    /// Declare a stacking container or an overlaid child.
    Stack {
        /// Establish the containing stack for absolute layers.
        relative: bool,
        /// Position this child over the stack's base.
        absolute: bool,
    },
    /// Stretch an absolute layer to every edge of its containing stack.
    Inset,
    /// Apply a change restricted to drawing properties.
    Paint(
        /// Typed color or opacity update used during painting.
        PaintChange,
    ),
    /// Set the thickness of the box outline.
    BorderWidth(
        /// Border width in logical pixels.
        f32,
    ),
    /// Set the rounding applied to the box corners.
    Radius(
        /// Corner radius in logical pixels.
        f32,
    ),
    /// Apply a preset elevation effect.
    Shadow(
        /// Requested shadow strength, including the option to disable it.
        Shadow,
    ),
    /// Choose a role from the configured font families.
    Font(
        /// Typography role used to resolve the actual font.
        FontRole,
    ),
    /// Set the size of rendered glyphs.
    FontSize(
        /// Positive font size in logical pixels up to one million.
        f32,
    ),
    /// Assign a numeric font weight.
    Weight(
        /// Weight from 100 through 900 in increments of 100.
        u16,
    ),
    /// Set vertical space allocated to each text line.
    LineHeight(
        /// Line height in pixels, with zero selecting normal metrics.
        f32,
    ),
    /// Control wrapping inside text content.
    NoWrap(
        /// True to keep text on one line.
        bool,
    ),
    /// Select ellipsis treatment for truncated text.
    Ellipsis(
        /// True to mark clipped text with an ellipsis.
        bool,
    ),
}

/// Partial axis assignments. An omitted overflow declaration must leave the
/// other axis alone when a longhand follows the shorthand.
#[derive(Default, Clone, Copy)]
pub struct Axis {
    /// Latest explicit sizing rule, absent when this axis has no size assignment.
    pub size: Option<Size>,
    /// Whether the latest overflow assignment requests scrolling, absent for an untouched axis.
    pub scroll: Option<bool>,
}

impl Axis {
    /// Apply a size or overflow change to its axis while preserving all unrelated assignments.
    pub fn record(axes: &mut [Self; 2], change: Change) {
        match change {
            Change::Width(size) => axes[0].size = Some(size),
            Change::Height(size) => axes[1].size = Some(size),
            Change::OverflowX(mode) => axes[0].scroll = Some(matches!(mode, Overflow::Scroll)),
            Change::OverflowY(mode) => axes[1].scroll = Some(matches!(mode, Overflow::Scroll)),
            _ => {}
        }
    }

    /// Return true only when this axis explicitly enables scrolling.
    pub fn scrolling(self) -> bool {
        self.scroll == Some(true)
    }

    /// A fixed outer extent can still contain unbounded scrolling content.
    /// Only the compiler can establish a definite bound for a percentage.
    pub fn unbounded(self, outer: bool, bounded: bool) -> Option<bool> {
        let free = outer && !bounded && !matches!(self.size, Some(Size::Fixed(_)));
        if free
            && matches!(
                self.size,
                Some(Size::Fill | Size::Portion(_) | Size::Ratio(_))
            )
        {
            return None;
        }
        Some(free || self.scrolling())
    }
}

impl Rule {
    /// Restrict minimum-width container conditions to grid column declarations.
    pub fn check_container(&self) -> Result<()> {
        if self.min_width.is_some() && self.property != "grid-template-columns" {
            return Err(self
                .at
                .error("@container currently requires equal grid columns"));
        }
        Ok(())
    }

    /// Reject layout changes under pointer and visible-focus state selectors.
    pub fn check_draw(&self, writes_layout: bool) -> Result<()> {
        if self.selector.draw_mask() != 0 && writes_layout {
            return Err(self
                .at
                .error("pointer and focus states cannot change layout"));
        }
        Ok(())
    }
}

/// Borrow a rule and its resolved value for each supported theme.
#[derive(Clone, Copy)]
pub struct ResolvedRule<'a> {
    /// Original property declaration supplying selector, location and container constraints.
    rule: &'a Rule,
    /// Value after resolving the light theme's token chain.
    pub light: &'a str,
    /// Corresponding value after dark theme resolution.
    dark: &'a str,
}

impl Sheet {
    /// Resolve both themes and reject theme-dependent values outside the supported color
    /// properties.
    pub fn resolve_rule<'a>(
        &'a self,
        shared: &'a Self,
        rule: &'a Rule,
    ) -> Result<ResolvedRule<'a>> {
        let (light, dark) = self.themes(shared, &rule.value, &rule.at)?;
        if light != dark
            && !matches!(
                rule.property.as_str(),
                "color" | "background" | "border-color"
            )
        {
            return Err(rule.at.error("only paint may vary between themes"));
        }
        Ok(ResolvedRule { rule, light, dark })
    }

    /// Parse a resolved declaration into its ordered typed assignments or diagnose invalid property
    /// values.
    pub fn changes(&self, shared: &Self, resolved: ResolvedRule<'_>) -> Result<Vec<Change>> {
        use Change::*;
        let ResolvedRule { rule, light, dark } = resolved;
        let at = &rule.at;
        let property = rule.property.as_str();
        let invalid = || at.error(format!("unsupported {property}: {light}"));
        let mut changes = Vec::new();
        let lengths = |value: &str| {
            value
                .split_whitespace()
                .map(|part| length(self.token(shared, part, "light", at)?, at))
                .collect::<Result<Vec<_>>>()
        };
        let change = match property {
            "box-sizing" if matches!(light, "border-box" | "content-box") => {
                BorderBox(light == "border-box")
            }
            "flex" | "flex-basis" | "flex-grow" | "flex-shrink" => {
                let number = |part: &str| {
                    part.parse::<f32>()
                        .ok()
                        .filter(|x| x.is_finite() && *x >= 0.0)
                        .ok_or_else(invalid)
                };
                let basis = |part: &str| -> Result<Change> {
                    Ok(Basis(if part == "auto" {
                        FlexBasis::Fit
                    } else {
                        FlexBasis::Fixed(length(part, at)?)
                    }))
                };
                match property {
                    "flex-grow" => Grow(number(light)?),
                    "flex-shrink" => Shrink(number(light)?),
                    "flex-basis" => basis(light)?,
                    _ => {
                        let parts: Vec<_> = light.split_whitespace().collect();
                        let (grow, shrink, base) = match parts.as_slice() {
                            ["none"] => (0., 0., "auto"),
                            ["auto"] => (1., 1., "auto"),
                            ["initial"] => (0., 1., "auto"),
                            [base] if base.ends_with("px") => (1., 1., *base),
                            [grow] => (number(grow)?, 1., "0"),
                            [grow, base] if base.ends_with("px") || *base == "auto" => {
                                (number(grow)?, 1., *base)
                            }
                            [grow, shrink] => (number(grow)?, number(shrink)?, "0"),
                            [grow, shrink, base] => (number(grow)?, number(shrink)?, *base),
                            _ => return Err(invalid()),
                        };
                        changes.extend([Grow(grow), Shrink(shrink)]);
                        basis(base)?
                    }
                }
            }
            "padding" | "margin" => {
                let sizes = match lengths(light)?.as_slice() {
                    [all] => [*all; 4],
                    [y, x] => [*y, *x, *y, *x],
                    [top, x, bottom] => [*top, *x, *bottom, *x],
                    [a, b, c, d] => [*a, *b, *c, *d],
                    _ => return Err(invalid()),
                };
                return Ok(sizes
                    .into_iter()
                    .enumerate()
                    .map(|(i, v)| {
                        if property == "padding" {
                            Padding(i, v)
                        } else {
                            Margin(i, v)
                        }
                    })
                    .collect());
            }
            "padding-top" | "padding-right" | "padding-bottom" | "padding-left" | "margin-top"
            | "margin-right" | "margin-bottom" | "margin-left" => {
                let (prop, edge) = property.split_once('-').unwrap();
                let side = ["top", "right", "bottom", "left"]
                    .iter()
                    .position(|&key| key == edge)
                    .unwrap();
                let px = length(light, at)?;
                if prop == "padding" {
                    Padding(side, px)
                } else {
                    Margin(side, px)
                }
            }
            "gap" => {
                let (gap, column) = match lengths(light)?.as_slice() {
                    [both] => (*both, *both),
                    [row, column] => (*row, *column),
                    _ => return Err(invalid()),
                };
                Gap {
                    gap,
                    row_gap: None,
                    column_gap: (gap != column).then_some(column),
                }
            }
            "row-gap" => RowGap(length(light, at)?),
            "column-gap" => ColumnGap(length(light, at)?),
            "scrollbar-width" => ScrollWidth(length(light, at)?),
            "scrollbar-spacing" => ScrollSpacing(length(light, at)?),
            "min-width" => MinWidth(length(light, at)?),
            "min-height" => MinHeight(length(light, at)?),
            "max-width" => MaxWidth(length(light, at)?),
            "max-height" => MaxHeight(length(light, at)?),
            "border-radius" => Radius(length(light, at)?),
            "line-height" if light == "normal" => LineHeight(0.),
            "font-size" | "line-height" => {
                let px = length(light, at)?;
                if px == 0. {
                    return Err(invalid());
                }
                if property == "font-size" {
                    FontSize(px)
                } else {
                    LineHeight(px)
                }
            }
            "width" | "height" => {
                let size = match light {
                    "fill" | "100%" => Size::Fill,
                    "auto" | "shrink" => Size::Shrink,
                    _ if light.ends_with('%') => {
                        let ratio = percentage(light, at).map_err(|_| invalid())?;
                        if ratio == 1. {
                            Size::Fill
                        } else {
                            Size::Ratio(ratio)
                        }
                    }
                    _ if light.ends_with("fr") => Size::Portion(
                        light[..light.len() - 2]
                            .parse::<u16>()
                            .ok()
                            .filter(|p| *p > 0)
                            .ok_or_else(invalid)?,
                    ),
                    _ => Size::Fixed(length(light, at)?),
                };
                if property == "width" {
                    Width(size)
                } else {
                    Height(size)
                }
            }
            "display" => Display(match light {
                "block" => self::Display::Block,
                "inline-block" => self::Display::InlineBlock,
                "inline" => self::Display::Inline,
                "inline-flex" => self::Display::InlineFlex,
                "flex" => self::Display::Flex,
                "grid" => self::Display::Grid,
                "none" => self::Display::None,
                _ => return Err(invalid()),
            }),
            "flex-direction" if matches!(light, "row" | "column") => Horizontal(light == "row"),
            "flex-wrap" if matches!(light, "wrap" | "nowrap") => Wrap(light == "wrap"),
            "align-items"
                if matches!(
                    light,
                    "start" | "left" | "center" | "end" | "stretch" | "baseline"
                ) =>
            {
                Align {
                    center: light == "center",
                    end: light == "end",
                    stretch: light == "stretch",
                    baseline: light == "baseline",
                }
            }
            "justify-content"
                if matches!(light, "start" | "left" | "center" | "end" | "space-between") =>
            {
                Justify {
                    center: light == "center",
                    end: light == "end",
                    between: light == "space-between",
                }
            }
            "text-align" if matches!(light, "start" | "left" | "center" | "end" | "right") => {
                TextAlign {
                    center: light == "center",
                    end: matches!(light, "end" | "right"),
                }
            }
            "grid-auto-rows" => EqualRows(match light {
                "auto" => None,
                "1fr" => Some(false),
                "minmax(0, 1fr)" => Some(true),
                _ => return Err(invalid()),
            }),
            "grid-template-columns" => {
                let (columns, minimum) =
                    if let Some(tracks) = light.strip_prefix("repeat(auto-fill,") {
                        let size = tracks
                            .trim()
                            .strip_prefix("minmax(")
                            .and_then(|track| track.strip_suffix("))"))
                            .and_then(|track| track.split_once(','))
                            .filter(|(_, max)| max.trim() == "1fr")
                            .ok_or_else(invalid)?
                            .0;
                        let minimum = length(size.trim(), at)?;
                        if minimum < 1.0 || rule.min_width.is_some() {
                            return Err(invalid());
                        }
                        (1, minimum)
                    } else {
                        let items: Vec<_> = light.split_whitespace().collect();
                        if items.is_empty()
                            || items.len() > 32
                            || items.iter().any(|x| *x != "1fr")
                            || (rule.min_width.is_some() && items.len() < 2)
                        {
                            return Err(invalid());
                        }
                        (items.len(), 0.0)
                    };
                Columns {
                    count: columns,
                    minimum,
                    breakpoint: rule.min_width.unwrap_or_default(),
                }
            }
            "position" if matches!(light, "absolute" | "relative") => {
                let relative = light == "relative";
                Stack {
                    relative,
                    absolute: !relative,
                }
            }
            "inset" if light == "0" => Inset,
            "overflow" | "overflow-x" | "overflow-y" => {
                let mode = match light {
                    "auto" => Overflow::Scroll,
                    "hidden" => Overflow::Hidden,
                    "clip" => Overflow::Clip,
                    _ => return Err(invalid()),
                };
                match property {
                    "overflow-x" => OverflowX(mode),
                    "overflow-y" => OverflowY(mode),
                    _ => {
                        changes.push(OverflowX(if light == "auto" {
                            Overflow::Visible
                        } else {
                            mode
                        }));
                        OverflowY(mode)
                    }
                }
            }
            "font-weight" => Weight(
                light
                    .parse::<u16>()
                    .ok()
                    .filter(|n| (100..=900).contains(n) && n % 100 == 0)
                    .ok_or_else(invalid)?,
            ),
            "font-family" => Font(match light {
                "primary" => FontRole::Primary,
                "secondary" => FontRole::Secondary,
                "mono" => FontRole::Mono,
                "serif" => FontRole::Serif,
                "control" => FontRole::Control,
                _ => return Err(invalid()),
            }),
            "white-space" if matches!(light, "normal" | "nowrap") => NoWrap(light == "nowrap"),
            "text-overflow" if matches!(light, "clip" | "ellipsis") => {
                Ellipsis(light == "ellipsis")
            }
            "color" => Paint(PaintChange::Color(ink(light, dark, at)?)),
            "background" => Paint(PaintChange::Background(ink(light, dark, at)?)),
            "border-color" => Paint(PaintChange::BorderColor(ink(light, dark, at)?)),
            "opacity" => Paint(PaintChange::Opacity(fraction(light, at)?)),
            "border" => {
                let parts: Vec<_> = light.split_whitespace().collect();
                let [width, "solid", color] = &parts[..] else {
                    return Err(invalid());
                };
                changes.push(BorderWidth(length(
                    self.token(shared, width, "light", at)?,
                    at,
                )?));
                Paint(PaintChange::BorderColor(ink(
                    self.token(shared, color, "light", at)?,
                    self.token(shared, color, "dark", at)?,
                    at,
                )?))
            }
            "box-shadow" => Shadow(match light {
                "none" => self::Shadow::None,
                "small" => self::Shadow::Small,
                "medium" => self::Shadow::Medium,
                _ => return Err(invalid()),
            }),
            _ => return Err(invalid()),
        };
        changes.push(change);
        Ok(changes)
    }
}
