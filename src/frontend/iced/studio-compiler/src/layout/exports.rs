//! The PaneLayout capability consumes these site exports. Declare the keys and
//! their units once for both installation readers and the typed renderers.
use super::{
    Tokens, Unit,
    syntax::{Result, Span},
};

/// Pair the four-channel light and dark colors for a single application role.
type Swatch = [[u8; 4]; 2];

/// Declare indexed export keys and their typed readers together so installation validates every
/// required token.
macro_rules! keys {
    ($kind:ident, $value:ty, $read:ident { $($key:ident => $name:literal $(: $unit:ident)?),+ $(,)? }) => {
        #[derive(Clone,Copy,Debug)]
        //// Index a required layout token by its order in the declared export family.
        pub enum $kind { $($key),+ }
        impl $kind {
            //// Number of required entries and length of the bound value array.
            const COUNT:usize=[$($name),+].len();
            //// Read all declared tokens in index order, propagating the first missing name or type
            //// mismatch.
            fn read(at:&Span,tokens:&Tokens)->Result<[$value;Self::COUNT]> {
                Ok([$(tokens.$read(at,$name $(,Unit::$unit)?)?),+])
            }
        }
    };
}

keys!(Number, f32, number {
    //// Corner radius applied to controls in logical pixels.
    ControlRadius => "control-radius": Pixels,
    //// Navigation rail width in logical pixels, capped at half the available width.
    RailWidth => "rail-width": Pixels,
    //// Inner padding deducted from the masthead's available width.
    MastPadding => "mast-padding": Pixels,
    //// Pixel spacing between masthead groups.
    MastGap => "mast-gap": Pixels,
    //// Preferred share of available width assigned to the sidebar.
    SidebarPortion => "sidebar-portion": Fraction,
    //// Lower width bound for the sidebar in pixels.
    SidebarMin => "sidebar-min": Pixels,
    //// Upper width bound for the sidebar in pixels.
    SidebarMax => "sidebar-max": Pixels,
    //// Narrowest preferred inspector panel width in pixels.
    InspectorMin => "inspector-min": Pixels,
    //// Largest inspector panel width in pixels.
    InspectorMax => "inspector-max": Pixels,
    //// Preferred share of workspace width for the inspector.
    InspectorPortion => "inspector-portion": Fraction,
    //// Pixel width used for a drawer presentation.
    DrawerWidth => "drawer-width": Pixels,
    //// Height reserved for the command area. A nonpositive value disables that area.
    CommandHeight => "command-height": Pixels,
    //// Spacing in pixels between neighboring panes.
    PaneGap => "pane-gap": Pixels,
    //// Inset around the main working area in pixels.
    WorkPadding => "work-padding": Pixels,
    //// Height of the gallery strip. A nonpositive height suppresses it.
    StripHeight => "strip-height": Pixels,
    //// Maximum inset used when positioning an image inside a gallery tile.
    TileInset => "tile-inset": Pixels,
    //// Preferred height in pixels for a gallery tile's caption.
    CaptionHeight => "caption-height": Pixels,
    //// Minimum tile pitch at which a gallery caption can appear.
    CaptionMin => "caption-min": Pixels,
    //// Share of the metrics layout allotted to the leading plot.
    LeadPlot => "lead-plot": Fraction,
    //// Requested plot grid column count, clamped to one through eight before conversion to an
    //// integer and limited by available width.
    PlotColumns => "plot-columns": Number,
    //// Minimum horizontal space requested by each chart in pixels.
    PlotMinWidth => "plot-min-width": Pixels,
    //// Minimum vertical space requested by each chart in pixels.
    PlotMinHeight => "plot-min-height": Pixels,
    //// Separation between neighboring charts in pixels.
    PlotGap => "plot-gap": Pixels,
    //// Base text size for route labels in pixels.
    RouteFont => "route-font": Pixels,
    //// Base size of the brand mark before navigation typography scaling.
    BrandSize => "brand-size": Pixels,
});

keys!(ColorToken, Swatch, color {
    //// Default foreground for readable text and glyphs.
    Ink => "ink",
    //// Lower-emphasis foreground for supporting text.
    Secondary => "secondary",
    //// Background of ordinary panel content.
    Panel => "panel",
    //// Background feedback while the pointer is over a control.
    Hover => "hover",
    //// Background feedback during a press.
    Pressed => "pressed",
    //// Accent wash for lightly emphasized content.
    Tint => "tint",
    //// Default boundary color between controls and surfaces.
    Edge => "edge",
    //// Primary accent used to distinguish active elements.
    Primary => "primary",
    //// Muted foreground for controls that cannot be used.
    Disabled => "disabled",
    //// Base background beneath panels and controls.
    Ground => "ground",
    //// Inset surface color for recessed content.
    Well => "well",
    //// Background for elevated or overlaid content.
    Raised => "raised",
    //// Surface treatment for an unavailable panel or control.
    DisabledPanel => "disabled-panel",
    //// Outline color for a hovered control.
    HoverEdge => "hover-edge",
    //// High-emphasis color for prominent content.
    Strong => "strong",
    //// Outline distinguishing the current selection.
    SelectedEdge => "selected-edge",
    //// Default fill for an action control.
    Action => "action",
    //// Action fill while the pointer is over the control.
    ActionHover => "action-hover",
    //// Action fill while the control is being pressed.
    ActionPressed => "action-pressed",
    //// Contrasting content color placed over the action fill.
    OnAction => "on-action",
    //// Color identifying destructive actions or error state.
    Danger => "danger",
    //// Color identifying successful results.
    Success => "success",
    //// Background behind the image viewing area.
    Viewport => "viewport",
    //// Surface behind plotted metric traces.
    PlotSurface => "plot-surface",
    //// Trace color assigned to training loss.
    PlotLoss => "plot-loss",
    //// Trace color assigned to average precision.
    PlotAp => "plot-ap",
    //// Trace color assigned to recall.
    PlotRecall => "plot-recall",
    //// Trace color assigned to a rate series.
    PlotRate => "plot-rate",
});

/// Complete typed palette and dimensions resolved before a layout becomes usable.
pub struct Application {
    /// Unit-checked measurements in numeric export order.
    numbers: [f32; Number::COUNT],
    /// Both theme palettes in color export order.
    colors: [Swatch; ColorToken::COUNT],
}

impl Application {
    /// Resolve all mandatory numeric and color exports or return a diagnostic at the missing or
    /// invalid binding.
    pub fn bind(at: &Span, tokens: &Tokens) -> Result<Self> {
        Ok(Self {
            numbers: Number::read(at, tokens)?,
            colors: ColorToken::read(at, tokens)?,
        })
    }
    /// Return the prevalidated magnitude associated with a measurement key.
    pub fn number(&self, key: Number) -> f32 {
        self.numbers[key as usize]
    }
    /// Select the light or dark four-channel swatch by role.
    pub fn color(&self, key: ColorToken, dark: bool) -> [u8; 4] {
        self.colors[key as usize][usize::from(dark)]
    }
}
