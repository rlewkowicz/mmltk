//! Values resolved by the site compiler. Layout is independent of light/dark
//! paint selection and pointer state, just as in the underlying Iced widgets.
use crate::fluent_theme::{self as theme, Theme};
use iced::widget::{button, container};
use iced::{Background, Color, Font, Length, Padding, Vector};

pub(super) use super::reader::values::{Display, FontRole, Ink as Paint, Shadow};

impl Paint {
    /// Preserve an Iced color as literal RGBA channels independent of theme tokens.
    pub(super) const fn dynamic(Color { r, g, b, a }: Color) -> Self {
        Self::Color([r, g, b, a])
    }

    /// Resolve an ink token in the current theme, leaving inherited color unspecified.
    pub(super) fn color(self, theme: &Theme) -> Option<Color> {
        let tokens = theme.tokens();
        Some(match self {
            Self::Inherit => return None,
            Self::CanvasText => super::control::ink(theme, false),
            Self::Color([r, g, b, a]) => Color { r, g, b, a },
            Self::Transparent => Color::TRANSPARENT,
            Self::Primary => tokens.brand_foreground1,
            Self::Secondary => tokens.neutral_foreground2,
            Self::Navigation => tokens.neutral_background1,
            Self::Success => return theme::text_success(theme).color,
            Self::Warning => return theme::text_warning(theme).color,
            Self::Danger => tokens.status_danger_foreground1,
            Self::Surface => tokens.neutral_background1,
            Self::Rgba(light, dark) => {
                let [r, g, b, a] = if theme.is_dark() { dark } else { light };
                Color::from_rgba8(r, g, b, a as f32 / 255.0)
            }
            Self::Card
            | Self::Modal
            | Self::Shell
            | Self::Sidebar
            | Self::Workspace
            | Self::Header
            | Self::Backdrop
            | Self::SidebarHeader
            | Self::WorkspaceHeader
            | Self::CardHeader
            | Self::CardHeaderInner => {
                let style = self.panel(theme);
                if let Some(Background::Color(color)) = style.background {
                    color
                } else {
                    style.border.color
                }
            }
        })
    }

    /// Start a container style from a semantic panel role or resolved background.
    pub(super) fn panel(self, theme: &Theme) -> container::Style {
        match self {
            Self::Card => theme::container_card(theme),
            Self::Modal => theme::container_modal(theme),
            Self::Shell => theme::container_shell(theme),
            Self::Sidebar => theme::container_sidebar(theme),
            Self::Workspace => theme::container_workspace(theme),
            Self::Header => theme::container_header_shadow(theme),
            Self::Backdrop => container::Style {
                background: Some(Color::from_rgba(0.0, 0.0, 0.0, 0.76).into()),
                ..Default::default()
            },
            Self::SidebarHeader => theme::card_header_outer(theme::container_sidebar(theme)),
            Self::WorkspaceHeader => theme::card_header_outer(theme::container_workspace(theme)),
            Self::CardHeader => theme::card_header_outer(theme::container_card(theme)),
            Self::CardHeaderInner => theme::card_header_inner(theme),
            _ => container::Style {
                background: self.color(theme).map(Into::into),
                ..Default::default()
            },
        }
    }
}

/// Groups state-dependent ink and opacity independently of box geometry.
#[derive(Clone, Copy, PartialEq)]
pub(super) struct Palette {
    /// Selects text ink unless the enclosing widget supplies it.
    pub(super) color: Paint,
    /// Chooses a panel role or fill behind the content.
    pub(super) background: Paint,
    /// Overrides the outline ink independently of its thickness.
    pub(super) border_color: Paint,
    /// Scales alpha when drawing the resolved colors.
    pub(super) opacity: f32,
}
impl Default for Palette {
    /// Inherit all three paints at full opacity.
    fn default() -> Self {
        Self {
            color: Paint::Inherit,
            background: Paint::Inherit,
            border_color: Paint::Inherit,
            opacity: 1.0,
        }
    }
}

/// Carries the surviving pointer and focus declarations with their captured view conditions.
/// Capture the current view’s boolean conditions before retaining a paint callback.
#[derive(Clone, Copy)]
pub(super) struct ButtonPaint<Update = fn(&mut Palette, bool, bool, bool)> {
    /// Records whether keyboard focus should be visible on this button.
    pub(super) focus_visible: bool,
    /// Recompute the palette from hover, press and visible focus flags in that order.
    pub(super) update: Update,
}

/// Holds the edge geometry and shadow applied over a theme style.
#[derive(Clone, Copy)]
pub(super) struct Decoration {
    /// Specifies outline thickness in pixels, with a negative value preserving the base width.
    pub(super) border_width: f32,
    /// Sets corner rounding in pixels, leaving the base radius intact when negative.
    pub(super) radius: f32,
    /// Selects the compiled shadow treatment for the box.
    pub(super) shadow: Shadow,
}

impl Default for Decoration {
    /// Defer border dimensions to the underlying style without requesting a shadow.
    fn default() -> Self {
        Self {
            border_width: -1.0,
            radius: -1.0,
            shadow: Shadow::None,
        }
    }
}

impl Decoration {
    /// Overlay explicit paint and decoration on a panel and apply opacity to its colors.
    pub(super) fn apply(self, paint: Palette, theme: &Theme, panel: &mut container::Style) {
        if let Some(value) = paint.color.color(theme) {
            panel.text_color = Some(value);
        }
        if let Some(value) = paint.border_color.color(theme) {
            panel.border.color = value;
        }
        if self.border_width >= 0.0 {
            panel.border.width = self.border_width;
        }
        if self.radius >= 0.0 {
            panel.border.radius = self.radius.into();
        }
        if self.shadow != Shadow::None {
            let step = if self.shadow == Shadow::Small {
                1.0
            } else {
                2.0
            };
            panel.shadow = iced::Shadow {
                color: Color::from_rgba(0., 0., 0., 0.16),
                offset: Vector::new(0.0, step),
                blur_radius: step * 3.0,
            };
        }
        if paint.opacity < 1.0 {
            panel.text_color = panel.text_color.map(|color| fade(color, paint.opacity));
            if let Some(Background::Color(color)) = &mut panel.background {
                *color = fade(*color, paint.opacity);
            }
            panel.border.color = fade(panel.border.color, paint.opacity);
            panel.shadow.color = fade(panel.shadow.color, paint.opacity);
        }
    }
}

/// Carries the text sizing and wrapping policy for a control hint.
#[derive(Clone, Copy, Default)]
pub(super) struct Tooltip {
    /// Permits a break inside a long word to fit the hint.
    pub(super) wrap_anywhere: bool,
    /// Sets the size of the hint text independently of the control.
    pub(super) font_size: f32,
    /// Supplies the preferred extent of the tooltip along its text line.
    pub(super) width: f32,
    /// Caps the tooltip width before wrapping its contents.
    pub(super) max_width: f32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(dead_code)] // A given site need not use every supported element.
/// Selects the initial browser layout and typography rules for an element.
pub(super) enum Tag {
    /// Starts a generic block container for child flow.
    Div,
    /// Groups inline content while inheriting surrounding typography.
    Span,
    /// Marks a text leaf for inherited line and ink rules.
    Text,
    /// Associates descriptive inline content with a form control.
    Label,
    /// Uses second-level heading defaults including font-relative block margins.
    H2,
    /// Uses third-level heading defaults with one-em block margins.
    H3,
    /// Applies pressable control metrics and interaction paint.
    Button,
    /// Reserves a replaced element box for an image.
    Img,
    /// Represents a horizontal rule between content regions.
    Hr,
    /// Sizes a progress indicator using its resolved em when dimensions are automatic.
    Progress,
    /// Uses the independent toggle indicator and its control defaults.
    Checkbox,
    /// Uses the mutually exclusive option indicator.
    Radio,
    /// Initializes a choice field that opens an option list.
    Select,
    /// Establishes browser defaults for an editable text field.
    TextInput,
    /// Selects numeric field metrics and form control typography.
    Number,
    /// Represents a slider with a draggable thumb.
    Range,
}

/// Collects resolved layout, text and paint properties for one Studio node.
#[derive(Clone, Copy)]
pub(super) struct Style {
    /// Identifies the element whose intrinsic defaults seeded the cascade.
    pub(super) tag: Tag,
    /// Determines how the node arranges and participates in flow.
    pub(super) display: Display,
    /// Enables Studio control treatment in place of browser form defaults.
    pub(super) studio_control: bool,
    /// Includes padding and borders within specified dimensions when set.
    pub(super) border_box: bool,
    /// Stores top, right, bottom and left margins with negative sentinels for unset edges.
    pub(super) margin: [f32; 4],
    /// Weights this flex item when distributing spare main-axis space.
    pub(super) grow: f32,
    /// Weights this item when flex contents exceed the container extent.
    pub(super) shrink: f32,
    /// Provides the starting main-axis length before flex adjustment.
    pub(super) basis: Length,
    /// Requests cross-axis expansion to fill available space.
    pub(super) stretch: bool,
    /// Aligns participants using their text baselines.
    pub(super) baseline: bool,
    /// Packs the group against the trailing main-axis edge.
    pub(super) justify_end: bool,
    /// Overrides the shared gap between adjacent columns.
    pub(super) column_gap: Option<f32>,
    /// Supplies sizing constraints to the optional hover hint.
    pub(super) tooltip: Tooltip,
    /// Requests decoration that responds to the current motion frame.
    pub(super) motion: bool,
    /// Enables the animated border treatment for progress feedback.
    pub(super) progress_border: bool,
    /// Determines the breadth of the motion effect in pixels.
    pub(super) effect_width: f32,
    /// Selects the compiled animation sampled while painting.
    pub(super) animation: Option<super::Animation>,
    /// Stores inner spacing clockwise from the top edge in pixels.
    pub(super) padding: [f32; 4],
    /// Supplies default spacing between tracks on either axis.
    pub(super) gap: f32,
    /// Overrides the default size of a form indicator.
    pub(super) box_size: Option<f32>,
    /// Places a full-width detail slot after the specified leading grid cell.
    pub(super) detail_after: Option<usize>,
    /// Overrides the shared gap between neighboring rows.
    pub(super) row_gap: Option<f32>,
    /// Overrides the separation between scrolled content and the scrollbar.
    pub(super) scrollbar_spacing: Option<f32>,
    /// Sets the space occupied by the scroll track when specified.
    pub(super) scrollbar_width: Option<f32>,
    /// Carries the preferred inline length before applying width constraints.
    pub(super) width: Length,
    /// Carries the preferred block length before applying height constraints.
    pub(super) height: Length,
    /// Resolves a positive proportion against the containing content width when known.
    pub(super) width_fraction: f32,
    /// Resolves a positive proportion against the containing content height when known.
    pub(super) height_fraction: f32,
    /// Bounds vertical shrinkage in logical pixels.
    pub(super) min_height: f32,
    /// Bounds horizontal shrinkage in logical pixels.
    pub(super) min_width: f32,
    /// Limits vertical growth when finite.
    pub(super) max_height: f32,
    /// Limits horizontal growth when finite.
    pub(super) max_width: f32,
    /// Uses a row as the main flow direction.
    pub(super) horizontal: bool,
    /// Permits flex children to continue on another line.
    pub(super) wrap: bool,
    /// Layers children in a common rectangle.
    pub(super) stack: bool,
    /// Takes a positioned child out of ordinary flow.
    pub(super) absolute: bool,
    /// Specifies horizontal overflow before paired-axis resolution.
    pub(super) overflow_x: taffy::Overflow,
    /// Specifies vertical overflow before paired-axis resolution.
    pub(super) overflow_y: taffy::Overflow,
    /// Suppresses display of the affected element.
    pub(super) hidden: bool,
    /// Selects the native paired-group layout for a grid with a divider.
    pub(super) separator: bool,
    /// Supplies the requested column count for fixed or responsive grids.
    pub(super) columns: usize,
    /// Overrides the default equalization of grid row heights.
    pub(super) equal_rows: Option<bool>,
    /// Sets the width threshold for collapsing a responsive layout.
    pub(super) breakpoint: f32,
    /// Provides a track size for fitting repeated columns into available space.
    pub(super) auto_fill: f32,
    /// Center children along the cross axis.
    pub(super) align_center: bool,
    /// Places children at the far cross-axis edge.
    pub(super) align_end: bool,
    /// Centers the group along the main axis.
    pub(super) justify_center: bool,
    /// Distributes free main-axis space between adjacent children.
    pub(super) space_between: bool,
    /// Centers each line inside its available text bounds.
    pub(super) text_center: bool,
    /// Right-aligns text unless centering takes precedence.
    pub(super) text_end: bool,
    /// Sets the em size used for text and relative control measurements.
    pub(super) font_size: f32,
    /// Controls the vertical pitch of successive text lines.
    pub(super) line_height: f32,
    /// Set the numeric font weight, allowing the primary family to use its default face at zero.
    pub(super) font_weight: u16,
    /// Chooses the font family role for shaping and painting.
    pub(super) font: FontRole,
    /// Allows the user to select rendered text.
    pub(super) selectable: bool,
    /// Requests a truncation mark when the text cannot fit.
    pub(super) ellipsis: bool,
    /// Keeps text on a single line even when width is constrained.
    pub(super) nowrap: bool,
    /// Carries the resolved foreground, background, outline and opacity.
    pub(super) paint: Palette,
    /// Supplies edge dimensions and shadow for final painting.
    pub(super) decoration: Decoration,
}

impl Default for Style {
    /// Initialize neutral box constraints and inherited paint before applying element defaults.
    fn default() -> Self {
        Self {
            tag: Tag::Div,
            display: Display::Block,
            studio_control: false,
            border_box: false,
            margin: [0.0; 4],
            grow: 0.0,
            shrink: 1.0,
            basis: Length::Fit,
            stretch: true,
            baseline: false,
            justify_end: false,
            column_gap: None,
            tooltip: Tooltip::default(),
            motion: false,
            progress_border: false,
            effect_width: crate::fluent_theme::ACTIVE_BORDER_WIDTH,
            animation: None,
            padding: [0.0; 4],
            gap: 0.0,
            box_size: None,
            detail_after: None,
            row_gap: None,
            scrollbar_spacing: None,
            scrollbar_width: None,
            width: Length::Fit,
            height: Length::Fit,
            width_fraction: 0.0,
            height_fraction: 0.0,
            // The automatic minimum uses intrinsic content in flex and grid.
            // Explicit zero allows a track to shrink below that contribution.
            min_height: -1.0,
            min_width: -1.0,
            max_height: f32::INFINITY,
            max_width: f32::INFINITY,
            horizontal: true,
            wrap: false,
            stack: false,
            absolute: false,
            overflow_x: taffy::Overflow::Visible,
            overflow_y: taffy::Overflow::Visible,
            hidden: false,
            separator: false,
            columns: 1,
            equal_rows: None,
            breakpoint: 0.0,
            auto_fill: 0.0,
            align_center: false,
            align_end: false,
            justify_center: false,
            space_between: false,
            text_center: false,
            text_end: false,
            font_size: super::typography::DEFAULT_SIZE,
            line_height: 0.0,
            font_weight: 400,
            font: FontRole::Serif,
            selectable: false,
            ellipsis: false,
            nowrap: false,
            paint: Palette::default(),
            decoration: Decoration::default(),
        }
    }
}

/// Attach positive minimum and finite maximum limits to an Iced length.
fn dimension(base: Length, min: f32, max: f32) -> Length {
    let base = if min > 0.0 { base.min(min) } else { base };
    if max.is_finite() { base.max(max) } else { base }
}

/// Multiply only the alpha channel by the requested opacity.
fn fade(color: Color, opacity: f32) -> Color {
    Color {
        a: color.a * opacity,
        ..color
    }
}

impl Style {
    /// Check whether horizontal scrolling was explicitly requested.
    pub(super) fn scroll_x(&self) -> bool {
        self.overflow_x == taffy::Overflow::Scroll
    }

    /// Check whether vertical scrolling was explicitly requested.
    pub(super) fn scroll_y(&self) -> bool {
        self.overflow_y == taffy::Overflow::Scroll
    }

    /// Return horizontal and vertical clipping flags, omitting both when a viewport already clips.
    pub(super) fn clip_axes(&self) -> [bool; 2] {
        // A scrolling viewport already clips both axes.
        if self.scroll_x() || self.scroll_y() {
            return [false; 2];
        }
        let axes = self.track_overflow();
        [axes.x, axes.y].map(|axis| axis != taffy::Overflow::Visible)
    }

    /// Resolve coupled CSS overflow for sizing while reserving scrollbars for explicitly scrolling
    /// axes.
    pub(super) fn track_overflow(&self) -> taffy::Point<taffy::Overflow> {
        use taffy::Overflow::{Clip, Hidden, Scroll, Visible};
        let mut x = self.overflow_x;
        let mut y = self.overflow_y;
        if x.is_scroll_container() || y.is_scroll_container() {
            let compute = |axis| match axis {
                Visible => Scroll,
                Clip => Hidden,
                other => other,
            };
            x = compute(x);
            y = compute(y);
        }
        taffy::Point { x, y }
    }

    /// Distinguishes an unset margin from an authored zero during cascade and relative sizing.
    pub(super) const DEFAULT_MARGIN: f32 = -1.0;

    /// Resolve inherited properties before authored declarations. Form controls
    /// establish their own font and box model. A label around an input does not.
    pub(super) fn root(tag: Tag, studio_control: bool) -> Self {
        let mut value = Self::initial(tag, &Self::default(), studio_control);
        if matches!(
            tag,
            Tag::Div | Tag::Span | Tag::Text | Tag::Label | Tag::H2 | Tag::H3
        ) {
            value.paint.color = Paint::CanvasText;
        }
        value
    }

    /// Seed this element from inherited text properties and its control-specific defaults.
    pub(super) fn initial(tag: Tag, parent: &Self, studio_control: bool) -> Self {
        let mut value = Self {
            tag,
            studio_control,
            font: parent.font,
            font_size: parent.font_size,
            font_weight: parent.font_weight,
            line_height: parent.line_height,
            text_center: parent.text_center,
            text_end: parent.text_end,
            nowrap: parent.nowrap,
            selectable: parent.selectable,
            ..Self::default()
        };
        match tag {
            Tag::Div => {}
            Tag::Span | Tag::Text | Tag::Label => value.display = Display::Inline,
            Tag::H2 | Tag::H3 => {
                value.font_size *= if tag == Tag::H2 { 1.5 } else { 1.17 };
                value.margin = [Self::DEFAULT_MARGIN, 0., Self::DEFAULT_MARGIN, 0.];
                value.font_weight = 700;
            }
            Tag::Hr if !studio_control => {
                let margin = super::typography::app_px(value.font_size * 0.5);
                value.margin = [margin, Self::DEFAULT_MARGIN, margin, Self::DEFAULT_MARGIN];
                value.decoration.border_width = 1.0;
            }
            Tag::Hr => {}
            Tag::Img => value.display = Display::InlineBlock,
            Tag::Progress if !studio_control => {
                value.display = Display::InlineBlock;
                value.decoration.border_width = 1.0;
            }
            Tag::Checkbox | Tag::Radio if !studio_control => {
                value.display = Display::InlineBlock;
                value.border_box = true;
                value.decoration.border_width = 0.0;
                value.gap = 3.0;
            }
            _ => {
                value.display = Display::InlineBlock;
                value.border_box = studio_control || !matches!(tag, Tag::TextInput | Tag::Number);
                value.text_center = tag == Tag::Button;
                value.text_end = false;
                value.nowrap = tag == Tag::Select;
                value.selectable = false;
                value.font_weight = 400;
                value.line_height = 0.0;
                if studio_control {
                    value.font = FontRole::Primary;
                    value.font_size = 14.0;
                    if matches!(tag, Tag::Checkbox | Tag::Radio) {
                        value.gap = 8.0;
                    }
                    let p = match tag {
                        Tag::Select | Tag::TextInput => Padding::from([7, 9]),
                        _ => Padding::ZERO,
                    };
                    value.padding = [p.top, p.right, p.bottom, p.left];
                } else {
                    value.font = FontRole::Control;
                    value.font_size = super::typography::CONTROL_SIZE;
                    if tag == Tag::Range {
                        value.margin = [2.0; 4];
                    } else {
                        let horizontal = if matches!(tag, Tag::Button | Tag::Select) {
                            4.0
                        } else {
                            2.0
                        };
                        value.padding = [1.0, horizontal, 1.0, horizontal];
                        value.decoration.border_width = 2.0;
                    }
                }
            }
        }
        value
    }

    /// Fill unset heading margins from the resolved font size without replacing explicit zeros.
    pub(super) fn resolved_text(mut self) -> Self {
        let em = match self.tag {
            Tag::H2 => 0.83,
            Tag::H3 => 1.0,
            _ => return self,
        };
        for edge in [0, 2] {
            if self.margin[edge] == Self::DEFAULT_MARGIN {
                self.margin[edge] = super::typography::app_px(self.font_size * em);
            }
        }
        self
    }

    /// Resolve fractional lengths against known parent dimensions, allowing final layout to use the
    /// assigned content box.
    pub(super) fn in_parent(mut self, width: Option<f32>, height: Option<f32>) -> Self {
        if self.width_fraction > 0.0
            && let Some(width) = width
        {
            self.width = Length::Fixed(width * self.width_fraction);
        }
        if self.height_fraction > 0.0
            && let Some(height) = height
        {
            self.height = Length::Fixed(height * self.height_fraction);
        }
        self
    }

    /// Give automatic progress boxes a ten-em width and one-em height with border-box adjustments.
    pub(super) fn progress_dimensions(mut self) -> Self {
        let em = super::typography::app_px(self.font_size);
        let inset = if self.border_box {
            self.insets()
        } else {
            Padding::ZERO
        };
        if matches!(self.width, Length::Fit | Length::Shrink) {
            self.width = Length::Fixed(10. * em + inset.x());
        }
        if matches!(self.height, Length::Fit | Length::Shrink) {
            self.height = Length::Fixed(em + inset.y());
        }
        self
    }

    /// Return the nonnegative border thickness that contributes to layout.
    pub(super) fn border(self) -> f32 {
        self.decoration.border_width.max(0.0)
    }

    /// Combine padding with border thickness on each edge.
    pub(super) fn insets(self) -> Padding {
        let [top, right, bottom, left] = self.padding.map(|p| p + self.border());
        Padding {
            top,
            right,
            bottom,
            left,
        }
    }

    /// Compute the horizontal layout contribution including the box edges and both limits.
    pub(super) fn outer_width(self) -> Length {
        self.outer(
            self.width,
            self.min_width,
            self.max_width,
            self.insets().x(),
        )
    }
    /// Compute the vertical layout contribution including the box edges and both limits.
    pub(super) fn outer_height(self) -> Length {
        self.outer(
            self.height,
            self.min_height,
            self.max_height,
            self.insets().y(),
        )
    }
    /// Clamp fixed lengths and expand content-box constraints by the axis insets.
    pub(super) fn outer(self, value: Length, min: f32, max: f32, inset: f32) -> Length {
        let expand = |v: f32| {
            if self.border_box {
                v.max(inset)
            } else {
                v + inset
            }
        };
        let value = match value {
            Length::Fixed(px) => Length::Fixed(expand(px.clamp(min, max.max(min)))),
            other => other,
        };
        dimension(
            value,
            if min > 0.0 { expand(min) } else { 0.0 },
            expand(max.max(min)),
        )
    }

    /// Constrain the preferred width without expanding for box edges.
    pub(super) fn width(self) -> Length {
        dimension(self.width, self.min_width, self.max_width)
    }
    /// Constrain the preferred height without expanding for box edges.
    pub(super) fn height(self) -> Length {
        dimension(self.height, self.min_height, self.max_height)
    }
    /// Convert the four inner edges to Iced padding without adding the border.
    pub(super) fn padding(self) -> Padding {
        let [top, right, bottom, left] = self.padding;
        Padding {
            top,
            right,
            bottom,
            left,
        }
    }
    /// Select horizontal text alignment with centering taking priority over right alignment.
    pub(super) fn alignment(self) -> iced::alignment::Horizontal {
        if self.text_center {
            iced::alignment::Horizontal::Center
        } else if self.text_end {
            iced::Right
        } else {
            iced::Left
        }
    }
    /// Map the family role and numeric weight to an Iced override or retain the default primary
    /// face.
    pub(super) fn font(self) -> Option<Font> {
        use iced::font::Weight;
        if self.font_weight == 0 && self.font == FontRole::Primary {
            return None;
        }
        let font = match self.font {
            FontRole::Mono => Font::new("Source Code Pro"),
            FontRole::Serif => super::typography::SERIF,
            FontRole::Control => super::typography::CONTROL,
            FontRole::Primary | FontRole::Secondary => iced_fluent_theme::font::REGULAR,
        };
        let weight = match self.font_weight {
            100 => Weight::Thin,
            200 => Weight::ExtraLight,
            300 => Weight::Light,
            500 => Weight::Medium,
            600 => Weight::Semibold,
            700 => Weight::Bold,
            800 => Weight::ExtraBold,
            900 => Weight::Black,
            _ => Weight::Normal,
        };
        Some(Font { weight, ..font })
    }

    /// Build a themed text style callback only when paint, opacity or animation affects inherited
    /// ink.
    pub(super) fn text_paint(self) -> Option<impl Fn(&Theme) -> iced::widget::text::Style> {
        // Fluent already inherits the enclosing control's current text color.
        let Palette { color, opacity, .. } = self.paint;
        let animated = self.animation.is_some();
        if color == Paint::Inherit && opacity == 1.0 && !animated {
            return None;
        }
        Some(move |theme: &Theme| {
            let style = Palette {
                color,
                opacity,
                ..Default::default()
            }
            .at_frame(animated);
            let color = style
                .color
                .color(theme)
                .or_else(|| (style.opacity < 1.0).then(|| theme.tokens().neutral_foreground1))
                .map(|c| fade(c, style.opacity));
            iced::widget::text::Style { color }
        })
    }

    /// Check whether a background or decoration requires a paintable box.
    pub(super) fn has_box(self) -> bool {
        self.paint.background != Paint::Inherit || self.has_decoration()
    }

    /// Detect nondefault edges, shadow, motion, ink or opacity requiring explicit styling.
    pub(super) fn has_decoration(self) -> bool {
        self.motion
            || self.paint.border_color != Paint::Inherit
            || self.decoration.border_width >= 0.0
            || self.decoration.radius >= 0.0
            || self.decoration.shadow != Shadow::None
            || self.paint.color != Paint::Inherit
            || self.paint.opacity < 1.0
    }

    /// Create a theme callback that samples the current palette and decorates its panel.
    pub(super) fn container_paint(self) -> impl Fn(&Theme) -> container::Style {
        let animated = self.animation.is_some();
        move |theme| {
            let paint = self.paint.at_frame(animated);
            let mut panel = paint.background.panel(theme);
            self.decoration.apply(paint, theme, &mut panel);
            panel
        }
    }

    /// Check whether interaction rules, box paint or animation override standard button styling.
    pub(super) fn has_button_overrides(self, interactive: bool) -> bool {
        interactive || self.has_box() || self.animation.is_some()
    }

    /// Build a status-sensitive button style, applying pointer and focus rules only when enabled.
    pub(super) fn button_paint(
        self,
        selected: bool,
        focus_visible: bool,
        rules: Option<ButtonPaint<impl Fn(&mut Palette, bool, bool, bool) + Copy>>,
    ) -> impl Fn(&Theme, button::Status) -> button::Style {
        let animated = self.animation.is_some();
        move |theme, status| {
            let mut paint = self.paint.at_frame(animated);
            let disabled = status == button::Status::Disabled;
            let mut base = if !self.studio_control {
                let (background, border) = super::control::button(
                    theme,
                    disabled,
                    status == button::Status::Hovered,
                    status == button::Status::Pressed,
                );
                button::Style {
                    background: Some(background.into()),
                    border,
                    text_color: super::control::ink(theme, disabled),
                    ..Default::default()
                }
            } else if selected {
                theme::button_selected(theme, status)
            } else {
                match paint.background {
                    Paint::Primary => theme::button_primary(theme, status),
                    Paint::Navigation => theme::button_navigation(theme, status),
                    Paint::Warning => theme::button_workflow_preparing(theme, status),
                    Paint::Danger => theme::button_danger(theme, status),
                    _ => theme::button_secondary(theme, status),
                }
            };
            // Fluent has already applied the authored role, including its
            // disabled and selected variants. A winning state can repaint it.
            if self.studio_control
                && matches!(
                    paint.background,
                    Paint::Primary
                        | Paint::Warning
                        | Paint::Danger
                        | Paint::Secondary
                        | Paint::Navigation
                )
            {
                paint.background = Paint::Inherit;
            }
            if let Some(rules) = rules
                && status != button::Status::Disabled
            {
                (rules.update)(
                    &mut paint,
                    matches!(status, button::Status::Hovered | button::Status::Pressed),
                    status == button::Status::Pressed,
                    focus_visible,
                );
            }
            let mut panel = container::Style {
                text_color: Some(base.text_color),
                background: base.background,
                border: base.border,
                shadow: base.shadow,
                ..Default::default()
            };
            if let Some(color) = paint.background.color(theme) {
                panel.background = Some(color.into());
            }
            let decoration = super::control::decoration(self, paint);
            decoration.apply(paint, theme, &mut panel);
            base.text_color = panel.text_color.unwrap_or(base.text_color);
            base.background = panel.background;
            base.border = panel.border;
            base.shadow = panel.shadow;
            if self.motion {
                crate::view::shared::effect::observe_button(base);
            }
            base
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced::widget::button::Status;
    use std::mem::{size_of, size_of_val};

    #[test]
    fn inherited_text_resolves_color_and_opacity_at_draw_time() {
        use crate::studio::motion::{Animation, Clock, Easing, Keyframe};

        let mut style = Style::default();
        assert!(style.text_paint().is_none());
        style.paint.color = Paint::Secondary;
        let colored = style.text_paint().unwrap();
        style.paint.color = Paint::Inherit;
        style.paint.opacity = 0.5;
        let faded = style.text_paint().unwrap();
        style.paint.opacity = 1.0;
        style.animation = Some(Animation {
            duration_ms: 1000,
            easing: Easing::Linear,
            repeat: true,
            frames: &[(0.0, Keyframe::Opacity(0.5)), (1.0, Keyframe::Opacity(1.0))],
        });
        let animated = style.text_paint().unwrap();
        assert!(size_of_val(&animated) <= size_of::<(Paint, f32, bool)>());
        let mut clock = Clock::default();
        clock.reconcile(style.animation);
        for dark in [false, true] {
            let theme = theme::app_theme(dark);
            let tokens = theme.tokens();
            let half = Some(tokens.neutral_foreground1.scale_alpha(0.5));
            assert_eq!(colored(&theme).color, Some(tokens.neutral_foreground2));
            assert_eq!(faded(&theme).color, half);
            assert_eq!(animated(&theme).color, None);
            clock.paint(&theme, || assert_eq!(animated(&theme).color, half));
            assert_eq!(animated(&theme).color, None);
        }
    }

    #[test]
    fn panel_paint_preserves_theme_defaults_and_authored_overrides() {
        let mut style = Style::default();
        assert!(!style.has_box());
        style.paint.background = Paint::Card;
        assert!(style.has_box() && !style.has_decoration());
        let card = style.container_paint();

        style.paint.color = Paint::Secondary;
        style.paint.border_color = Paint::Primary;
        style.paint.opacity = 0.5;
        style.decoration = Decoration {
            border_width: 2.0,
            radius: 6.0,
            shadow: Shadow::Small,
        };
        assert!(style.has_decoration());
        let decorated = style.container_paint();
        assert!(size_of_val(&decorated) <= size_of::<(Palette, Decoration, bool)>());
        for dark in [false, true] {
            let theme = theme::app_theme(dark);
            assert_eq!(card(&theme), theme::container_card(&theme));
            let tokens = theme.tokens();
            let panel = decorated(&theme);
            let color = tokens.neutral_foreground2.scale_alpha(0.5);
            let background = tokens.neutral_background1.scale_alpha(0.5);
            assert_eq!(panel.text_color, Some(color));
            assert_eq!(panel.background, Some(background.into()));
            assert_eq!(
                panel.border.color,
                tokens.brand_foreground1.scale_alpha(0.5)
            );
            assert_eq!(panel.border.width, 2.0);
            assert_eq!(panel.border.radius.top_left, 6.0);
            assert_eq!(panel.shadow.color.a, 0.08);
        }
    }

    #[test]
    fn focus_selection_and_pointer_paint_respect_unavailable_controls() {
        for dark in [false, true] {
            let theme = theme::app_theme(dark);
            let base = Style::initial(Tag::Button, &Style::default(), true);
            assert!(!base.has_button_overrides(false));
            let hover = Color::from_rgb8(20, 30, 40);
            let pressed = Color::from_rgb8(80, 90, 100);
            let outline = Color::from_rgb8(50, 60, 70);
            let rules = Some(ButtonPaint {
                focus_visible: true,
                update: |paint: &mut Palette, hovered: bool, active: bool, focused: bool| {
                    if hovered {
                        paint.color = Paint::dynamic(hover);
                    }
                    if active {
                        paint.color = Paint::dynamic(pressed);
                    }
                    if focused {
                        paint.border_color = Paint::dynamic(outline);
                    }
                },
            });
            assert!(base.has_button_overrides(rules.is_some()));
            for selected in [true, false] {
                for status in [
                    Status::Active,
                    Status::Hovered,
                    Status::Pressed,
                    Status::Disabled,
                ] {
                    let before =
                        base.button_paint(selected, false, None::<ButtonPaint>)(&theme, status);
                    let expected = if selected {
                        theme::button_selected(&theme, status)
                    } else {
                        theme::button_secondary(&theme, status)
                    };
                    assert_eq!(before, expected);
                    let natural = base.button_paint(selected, false, rules)(&theme, status);
                    let focus = base.button_paint(selected, true, rules)(&theme, status);
                    assert_eq!(natural.border, before.border);
                    let text = match status {
                        Status::Active | Status::Disabled => before.text_color,
                        Status::Hovered => hover,
                        Status::Pressed => pressed,
                    };
                    assert_eq!(natural.text_color, text);
                    assert_eq!(focus.text_color, text);
                    assert_eq!(
                        focus.border.color,
                        if status == Status::Disabled {
                            before.border.color
                        } else {
                            outline
                        }
                    );
                    assert_eq!(focus.border.radius, before.border.radius);
                }
            }
            assert_eq!(super::super::data_paint(None), None);
            for color in [
                Color::from_rgb8(27, 85, 131),
                Color::from_rgba(0.123456, 0.234567, 0.345678, 0.456789),
            ] {
                let paint = Paint::dynamic(color);
                assert_eq!(super::super::data_paint(Some(color)), Some(paint));
                assert_eq!(super::super::data_paint(color), Some(paint));
                assert_eq!(paint.color(&theme), Some(color));
            }
        }
    }
}
