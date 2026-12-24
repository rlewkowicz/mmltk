//! The PaneLayout capability consumes these site exports. Declare the keys and
//! their units once for both installation readers and the typed renderers.
use super::{
    Tokens, Unit,
    syntax::{Result, Span},
};

type Swatch = [[u8; 4]; 2];

// Derive both the index and its corresponding initialization expression.
// Every field must be resolved before an application palette can exist.
macro_rules! keys {
    ($kind:ident, $value:ty, $read:ident { $($key:ident => $name:literal $(: $unit:ident)?),+ $(,)? }) => {
        #[derive(Clone,Copy,Debug)]
        pub enum $kind { $($key),+ }
        impl $kind {
            const COUNT:usize=[$($name),+].len();
            fn read(at:&Span,tokens:&Tokens)->Result<[$value;Self::COUNT]> {
                Ok([$(tokens.$read(at,$name $(,Unit::$unit)?)?),+])
            }
        }
    };
}

keys!(Number, f32, number {
    ControlRadius => "control-radius": Pixels,
    RailWidth => "rail-width": Pixels,
    MastPadding => "mast-padding": Pixels,
    MastGap => "mast-gap": Pixels,
    SidebarPortion => "sidebar-portion": Fraction,
    SidebarMin => "sidebar-min": Pixels,
    SidebarMax => "sidebar-max": Pixels,
    InspectorMin => "inspector-min": Pixels,
    InspectorMax => "inspector-max": Pixels,
    InspectorPortion => "inspector-portion": Fraction,
    DrawerWidth => "drawer-width": Pixels,
    CommandHeight => "command-height": Pixels,
    PaneGap => "pane-gap": Pixels,
    WorkPadding => "work-padding": Pixels,
    StripHeight => "strip-height": Pixels,
    TileInset => "tile-inset": Pixels,
    CaptionHeight => "caption-height": Pixels,
    CaptionMin => "caption-min": Pixels,
    LeadPlot => "lead-plot": Fraction,
    PlotColumns => "plot-columns": Number,
    PlotMinWidth => "plot-min-width": Pixels,
    PlotMinHeight => "plot-min-height": Pixels,
    PlotGap => "plot-gap": Pixels,
    RouteFont => "route-font": Pixels,
    BrandSize => "brand-size": Pixels,
});

keys!(ColorToken, Swatch, color {
    Ink => "ink",
    Secondary => "secondary",
    Panel => "panel",
    Hover => "hover",
    Pressed => "pressed",
    Tint => "tint",
    Edge => "edge",
    Primary => "primary",
    Disabled => "disabled",
    Ground => "ground",
    Well => "well",
    Raised => "raised",
    DisabledPanel => "disabled-panel",
    HoverEdge => "hover-edge",
    Strong => "strong",
    SelectedEdge => "selected-edge",
    Action => "action",
    ActionHover => "action-hover",
    ActionPressed => "action-pressed",
    OnAction => "on-action",
    Danger => "danger",
    Success => "success",
    Viewport => "viewport",
    PlotSurface => "plot-surface",
    PlotLoss => "plot-loss",
    PlotAp => "plot-ap",
    PlotRecall => "plot-recall",
    PlotRate => "plot-rate",
});

pub struct Application {
    numbers: [f32; Number::COUNT],
    colors: [Swatch; ColorToken::COUNT],
}

impl Application {
    pub fn bind(at: &Span, tokens: &Tokens) -> Result<Self> {
        Ok(Self {
            numbers: Number::read(at, tokens)?,
            colors: ColorToken::read(at, tokens)?,
        })
    }
    pub fn number(&self, key: Number) -> f32 {
        self.numbers[key as usize]
    }
    pub fn color(&self, key: ColorToken, dark: bool) -> [u8; 4] {
        self.colors[key as usize][usize::from(dark)]
    }
}
