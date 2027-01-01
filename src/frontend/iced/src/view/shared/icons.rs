use crate::fluent_theme::{Element, Theme};
use crate::generated::{AnnotationTool, FeatureId};
use iced::widget::{canvas, canvas::path::Builder};
use iced::{Color, Point, Rectangle, Size, mouse};
use std::cell::Cell;

/// Chooses vector artwork for navigation and workspace controls.
#[derive(Clone, Copy, PartialEq)]
pub(crate) enum Icon {
    /// Draw the symbol associated with an annotation tool.
    Tool(
        /// Tool identity determining the glyph geometry.
        AnnotationTool,
    ),
    /// Show a workspace-specific navigation symbol.
    Route(
        /// Feature whose route is being represented.
        FeatureId,
    ),
    /// Draw the application mark with a separate accent stripe.
    Brand,
    /// Show a two-by-two tile arrangement.
    Grid,
    /// Represent video capture with a camera outline.
    Camera,
    /// Show a stack of overlapping planes.
    Layers,
    /// Represent a packaged item with a three-dimensional box.
    Cube,
    /// Represent stored data with a cylindrical stack.
    Database,
    /// Identify a directory with a tabbed outline.
    Folder,
    /// Indicate configurable controls with horizontal sliders.
    Adjust,
    /// Show a cloud and upward transfer arrow.
    Cloud,
    /// Indicate expansion using rightward or downward orientation.
    Chevron(
        /// Point down when open and right when closed.
        bool,
    ),
    /// Represent computing resources with a chip outline.
    Compute,
    /// Represent preferences with a gear.
    Settings,
    /// Mark crop controls with intersecting corners and a diagonal.
    Crop,
    /// Indicate start with a filled play triangle.
    Start,
    /// Indicate stop with a filled square.
    Stop,
    /// Represent performance timing with a pulse trace.
    Timing,
    /// Show ordering controls with descending bars and an arrow.
    Sort,
    /// Represent undo with a backward bending arrow.
    Undo,
    /// Represent redo with a forward bending arrow.
    Redo,
    /// Indicate addition with a plus sign.
    Add,
    /// Indicate removal with a horizontal stroke.
    Remove,
    /// Show a circular target with alignment ticks.
    Center,
    /// Indicate acceptance with a check mark.
    Apply,
    /// Indicate dismissal with crossed strokes.
    Close,
    /// Show four framing corners for fitting content.
    Fit,
    /// Indicate folding with a vertical chevron.
    Disclosure(
        /// Point up when expanded and down when collapsed.
        bool,
    ),
}

/// Append a connected path through the given points, ignoring an empty slice.
fn line(path: &mut Builder, points: &[(f32, f32)]) {
    let Some((&(x, y), rest)) = points.split_first() else {
        return;
    };
    path.move_to(Point::new(x, y));
    for &(x, y) in rest {
        path.line_to(Point::new(x, y));
    }
}

impl Icon {
    /// Render a size-appropriate glyph using selection, availability and an optional theme color.
    pub(crate) fn view<'a, M: 'a>(
        self,
        selected: bool,
        enabled: bool,
        color: impl Fn(&Theme) -> Option<Color> + 'a,
    ) -> Element<'a, M> {
        let (width, height) = match self {
            Self::Brand => (30, 25),
            Self::Layers
            | Self::Cube
            | Self::Database
            | Self::Folder
            | Self::Adjust
            | Self::Cloud
            | Self::Chevron(_)
            | Self::Route(_)
            | Self::Camera
            | Self::Compute
            | Self::Timing
            | Self::Settings
            | Self::Disclosure(_) => (16, 16),
            _ => (20, 20),
        };
        canvas(Glyph {
            icon: self,
            selected,
            enabled,
            color,
        })
        .width(width)
        .height(height)
        .into()
    }

    /// Construct local vector geometry for this symbol and its variant.
    fn path(self) -> canvas::Path {
        use AnnotationTool as Tool;
        canvas::Path::new(|p| match self {
            Self::Brand => {
                for x in [0., 7., 14.] {
                    line(
                        p,
                        &[
                            (x, 17.),
                            (x + 6., 3.),
                            (x + 10., 3.),
                            (x + 4., 17.),
                            (x, 17.),
                        ],
                    );
                }
            }
            Self::Route(FeatureId::Train) => {
                line(p, &[(2., 3.), (2., 17.), (18., 17.)]);
                line(p, &[(5., 12.), (9., 8.), (12., 10.), (17., 4.)]);
                line(p, &[(14., 4.), (17., 4.), (17., 7.)]);
            }
            Self::Route(FeatureId::Validate) => {
                p.circle(Point::new(10., 10.), 8.);
                line(p, &[(6., 10.), (9., 13.), (14., 7.)]);
            }
            Self::Route(FeatureId::Predict) => {
                line(p, &[(6., 2.), (2., 2.), (2., 6.)]);
                line(p, &[(14., 2.), (18., 2.), (18., 6.)]);
                line(p, &[(2., 14.), (2., 18.), (6., 18.)]);
                line(p, &[(18., 14.), (18., 18.), (14., 18.)]);
                p.rectangle(Point::new(6., 6.), Size::new(8., 8.));
            }
            Self::Route(FeatureId::Export) => {
                line(p, &[(2., 9.), (2., 17.), (18., 17.), (18., 9.)]);
                line(p, &[(5., 7.), (10., 2.), (15., 7.)]);
                line(p, &[(10., 2.), (10., 13.)]);
            }
            Self::Route(FeatureId::Live) => {
                p.circle(Point::new(10., 10.), 1.5);
                for side in [-1., 1.] {
                    for r in [4., 7.] {
                        let x = 10. + r * side;
                        p.move_to(Point::new(x, 10. - r));
                        p.quadratic_curve_to(
                            Point::new(x + side * r * 0.62, 10.),
                            Point::new(x, 10. + r),
                        );
                    }
                }
            }
            Self::Route(FeatureId::Annotate) => {
                line(
                    p,
                    &[
                        (2., 18.),
                        (3., 13.),
                        (14., 2.),
                        (18., 6.),
                        (7., 17.),
                        (2., 18.),
                    ],
                );
                line(p, &[(11., 5.), (15., 9.)]);
                line(p, &[(12., 18.), (18., 18.)]);
            }
            Self::Grid | Self::Route(FeatureId::Explore) => {
                for x in [2., 11.5] {
                    for y in [2., 11.5] {
                        p.rectangle(Point::new(x, y), Size::new(6.5, 6.5));
                    }
                }
            }
            Self::Layers => {
                line(p, &[(2., 6.), (10., 2.), (18., 6.), (10., 10.), (2., 6.)]);
                for y in [10., 14.] {
                    line(p, &[(2., y), (10., y + 4.), (18., y)]);
                }
            }
            Self::Cube => {
                line(
                    p,
                    &[
                        (2., 6.),
                        (10., 1.5),
                        (18., 6.),
                        (18., 14.),
                        (10., 18.5),
                        (2., 14.),
                        (2., 6.),
                        (10., 10.5),
                        (18., 6.),
                    ],
                );
                line(p, &[(10., 10.5), (10., 18.5)]);
                line(p, &[(6., 4.), (14., 8.)]);
            }
            Self::Database => {
                for y in [4.5, 10., 15.5] {
                    p.move_to(Point::new(3., y));
                    p.quadratic_curve_to(Point::new(10., y + 4.5), Point::new(17., y));
                }
                p.move_to(Point::new(3., 4.5));
                p.quadratic_curve_to(Point::new(10., 0.), Point::new(17., 4.5));
                for x in [3., 17.] {
                    line(p, &[(x, 4.5), (x, 15.5)]);
                }
            }
            Self::Folder => {
                line(
                    p,
                    &[
                        (2., 16.),
                        (2., 4.),
                        (8., 4.),
                        (10., 6.5),
                        (18., 6.5),
                        (18., 16.),
                        (2., 16.),
                    ],
                );
                line(p, &[(2., 9.), (18., 9.)]);
            }
            Self::Adjust => {
                for (x, y) in [(7., 4.), (13., 10.), (8., 16.)] {
                    line(p, &[(2., y), (x - 2., y)]);
                    p.circle(Point::new(x, y), 2.);
                    line(p, &[(x + 2., y), (18., y)]);
                }
            }
            Self::Cloud => {
                p.move_to(Point::new(6., 16.));
                p.quadratic_curve_to(Point::new(-2., 14.), Point::new(3., 7.));
                p.quadratic_curve_to(Point::new(9., -2.), Point::new(14., 8.));
                p.quadratic_curve_to(Point::new(21., 8.), Point::new(18., 14.));
                p.line_to(Point::new(15., 16.));
                line(p, &[(7., 12.), (10., 9.), (13., 12.)]);
                line(p, &[(10., 9.), (10., 18.)]);
            }
            Self::Chevron(open) => {
                if open {
                    line(p, &[(5., 8.), (10., 13.), (15., 8.)]);
                } else {
                    line(p, &[(8., 5.), (13., 10.), (8., 15.)]);
                }
            }
            Self::Camera => {
                p.rectangle(Point::new(2., 4.), Size::new(11., 12.));
                line(p, &[(13., 8.), (18., 5.), (18., 15.), (13., 12.)]);
            }
            Self::Compute => {
                p.rectangle(Point::new(4., 4.), Size::new(12., 12.));
                p.rectangle(Point::new(7.5, 7.5), Size::new(5., 5.));
                for x in [7., 13.] {
                    for (y, z) in [(1., 4.), (16., 19.)] {
                        line(p, &[(x, y), (x, z)]);
                        line(p, &[(y, x), (z, x)]);
                    }
                }
            }
            Self::Settings => {
                p.circle(Point::new(10., 10.), 3.);
                let mut points = [(0., 0.); 33];
                for (i, point) in points.iter_mut().enumerate() {
                    let radius = if (i + 1) % 4 < 2 { 9. } else { 7. };
                    let angle = (i as f32 + 0.5) * std::f32::consts::TAU / 32.;
                    *point = (10. + angle.cos() * radius, 10. + angle.sin() * radius);
                }
                line(p, &points);
            }
            Self::Crop => {
                line(p, &[(1., 5.), (15., 5.), (15., 19.)]);
                line(p, &[(5., 1.), (5., 15.), (19., 15.)]);
                line(p, &[(2., 18.), (18., 2.)]);
            }
            Self::Start => line(p, &[(5., 2.5), (17., 10.), (5., 17.5), (5., 2.5)]),
            Self::Stop => p.rectangle(Point::new(4., 4.), Size::new(12., 12.)),
            Self::Timing => line(
                p,
                &[
                    (1., 10.),
                    (5., 10.),
                    (8., 3.),
                    (12., 17.),
                    (15., 10.),
                    (19., 10.),
                ],
            ),
            Self::Sort => {
                for (y, x) in [(5., 11.), (9., 9.), (13., 7.)] {
                    line(p, &[(2., y), (x, y)]);
                }
                line(p, &[(15., 3.), (15., 17.)]);
                line(p, &[(12., 14.), (15., 17.), (18., 14.)]);
            }
            Self::Tool(Tool::Select) => {
                line(p, &[(4., 2.), (16., 10.), (10., 11.), (8., 17.), (4., 2.)]);
            }
            Self::Tool(Tool::Box) => p.rectangle(Point::new(2.5, 4.), Size::new(15., 12.)),
            Self::Tool(Tool::MaskPaint) => {
                line(p, &[(8., 11.), (15., 3.), (17., 5.), (10., 13.)]);
                p.move_to(Point::new(9., 12.));
                p.bezier_curve_to(Point::new(3., 9.), Point::new(6., 16.), Point::new(2., 17.));
                p.quadratic_curve_to(Point::new(10., 18.), Point::new(10., 13.));
            }
            Self::Tool(Tool::MaskErase) => {
                line(p, &[(3., 12.), (12., 3.), (17., 8.), (8., 17.), (3., 12.)]);
                line(p, &[(6., 9.), (11., 14.)]);
                line(p, &[(8., 17.), (17., 17.)]);
            }
            Self::Tool(Tool::MaskFill) => {
                line(
                    p,
                    &[
                        (2., 10.),
                        (9., 3.),
                        (16., 10.),
                        (9., 17.),
                        (2., 10.),
                        (16., 10.),
                    ],
                );
                line(p, &[(6., 2.), (10., 6.)]);
                p.circle(Point::new(17., 15.), 1.);
            }
            Self::Tool(Tool::Spline) => {
                p.move_to(Point::new(4., 15.));
                p.bezier_curve_to(
                    Point::new(5., 2.),
                    Point::new(15., 17.),
                    Point::new(16., 4.),
                );
                p.circle(Point::new(3.5, 16.), 1.5);
                p.circle(Point::new(16.5, 3.), 1.5);
            }
            Self::Tool(Tool::Point) => {
                p.circle(Point::new(10., 10.), 3.);
                line(p, &[(10., 2.), (10., 5.)]);
                line(p, &[(10., 15.), (10., 18.)]);
                line(p, &[(2., 10.), (5., 10.)]);
                line(p, &[(15., 10.), (18., 10.)]);
            }
            Self::Tool(Tool::Skeleton) => {
                line(p, &[(4., 14.), (8., 6.), (15., 11.)]);
                for (x, y) in [(3., 16.), (9., 4.), (17., 12.)] {
                    p.circle(Point::new(x, y), 2.);
                }
            }
            Self::Tool(Tool::ColorSample) => {
                line(
                    p,
                    &[
                        (3., 17.),
                        (4., 12.),
                        (12., 4.),
                        (16., 8.),
                        (8., 16.),
                        (3., 17.),
                    ],
                );
                line(p, &[(10., 3.), (17., 10.)]);
                line(p, &[(13., 5.), (16., 2.), (18., 4.), (15., 7.)]);
            }
            Self::Add | Self::Remove => {
                line(p, &[(3., 10.), (17., 10.)]);
                if self == Self::Add {
                    line(p, &[(10., 3.), (10., 17.)]);
                }
            }
            Self::Apply => line(p, &[(3., 10.), (8., 15.), (17., 5.)]),
            Self::Close => {
                line(p, &[(4., 4.), (16., 16.)]);
                line(p, &[(16., 4.), (4., 16.)]);
            }
            Self::Center => {
                p.circle(Point::new(10., 10.), 6.);
                for (a, b) in [
                    ((10., 1.), (10., 6.)),
                    ((10., 14.), (10., 19.)),
                    ((1., 10.), (6., 10.)),
                    ((14., 10.), (19., 10.)),
                ] {
                    line(p, &[a, b]);
                }
            }
            Self::Disclosure(open) => {
                let (edge, center) = if open { (12., 7.) } else { (8., 13.) };
                line(p, &[(4., edge), (10., center), (16., edge)]);
            }
            Self::Fit => {
                line(p, &[(3., 8.), (3., 3.), (8., 3.)]);
                line(p, &[(12., 3.), (17., 3.), (17., 8.)]);
                line(p, &[(17., 12.), (17., 17.), (12., 17.)]);
                line(p, &[(8., 17.), (3., 17.), (3., 12.)]);
            }
            Self::Undo | Self::Redo => {
                let x = |x| if self == Self::Undo { x } else { 20. - x };
                line(p, &[(x(8.), 3.), (x(3.), 8.), (x(8.), 13.)]);
                p.move_to(Point::new(x(3.), 8.));
                p.line_to(Point::new(x(11.), 8.));
                p.quadratic_curve_to(Point::new(x(17.), 8.), Point::new(x(17.), 16.));
            }
        })
    }
}

/// Draws a themed icon on a cached canvas.
struct Glyph<F> {
    /// Theme callback supplying an optional color override for enabled icons.
    color: F,
    /// Vector symbol to render at the allocated size.
    icon: Icon,
    /// Whether ordinary active artwork receives brand emphasis.
    selected: bool,
    /// Whether to use normal coloring instead of disabled ink.
    enabled: bool,
}

/// Retains rendered geometry until artwork or resolved colors change.
#[derive(Default)]
struct State {
    /// Last icon, foreground and optional accent used for cache invalidation.
    key: Cell<Option<(Icon, Color, Option<Color>)>>,
    /// Canvas geometry reused for repeated draws at the same size.
    cache: canvas::Cache,
}

impl<M, F: Fn(&Theme) -> Option<Color>> canvas::Program<M, Theme> for Glyph<F> {
    /// Keep the glyph's appearance key and geometry cache in the widget tree.
    type State = State;

    /// Resolve disabled and selected colors and redraw scaled artwork when its cache key changes.
    fn draw(
        &self,
        state: &State,
        renderer: &iced::Renderer,
        theme: &Theme,
        bounds: Rectangle,
        _: mouse::Cursor,
    ) -> Vec<canvas::Geometry> {
        let tokens = theme.tokens();
        let ink = if !self.enabled {
            tokens.neutral_foreground_disabled
        } else if let Some(ink) = (self.color)(theme) {
            ink
        } else if self.icon == Icon::Start {
            tokens.neutral_foreground_on_brand
        } else if self.icon == Icon::Stop {
            Color::WHITE
        } else if self.icon == Icon::Apply {
            tokens.status_success_foreground1
        } else if self.icon == Icon::Close {
            tokens.status_danger_foreground1
        } else if self.selected {
            tokens.brand_foreground1
        } else if matches!(
            self.icon,
            Icon::Route(_)
                | Icon::Compute
                | Icon::Settings
                | Icon::Camera
                | Icon::Crop
                | Icon::Timing
                | Icon::Sort
        ) {
            tokens.neutral_foreground2
        } else {
            tokens.neutral_foreground1
        };
        let accent = (self.icon == Icon::Brand).then_some(tokens.brand_background);
        let key = Some((self.icon, ink, accent));
        if state.key.replace(key) != key {
            state.cache.clear();
        }
        vec![state.cache.draw(renderer, bounds.size(), |frame| {
            frame.scale(bounds.height / 20.);
            if matches!(self.icon, Icon::Start | Icon::Stop | Icon::Brand) {
                frame.fill(&self.icon.path(), ink);
                if let Some(color) = accent {
                    let accent = canvas::Path::new(|p| {
                        line(
                            p,
                            &[(14., 17.), (20., 3.), (24., 3.), (18., 17.), (14., 17.)],
                        )
                    });
                    frame.fill(&accent, color);
                }
                return;
            }
            let stroke = canvas::Stroke::default()
                .with_color(ink)
                .with_width(1.45)
                .with_line_cap(canvas::LineCap::Round)
                .with_line_join(canvas::LineJoin::Round);
            frame.stroke(&self.icon.path(), stroke);
        })]
    }
}
