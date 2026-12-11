use crate::fluent_theme::{Element, Theme};
use crate::generated::AnnotationTool;
use iced::widget::{canvas, canvas::path::Builder};
use iced::{Color, Point, Rectangle, Size, mouse};
use std::cell::Cell;

#[derive(Clone, Copy, PartialEq)]
pub(crate) enum Icon {
    Tool(AnnotationTool),
    Undo,
    Redo,
    Add,
    Remove,
    Center,
    Apply,
    Close,
    Fit,
    Disclosure(bool),
}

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
    pub(crate) fn view<'a, M: 'a>(self, selected: bool, enabled: bool) -> Element<'a, M> {
        canvas(Glyph {
            icon: self,
            selected,
            enabled,
        })
        .width(20)
        .height(20)
        .into()
    }

    fn path(self) -> canvas::Path {
        use AnnotationTool as Tool;
        canvas::Path::new(|p| match self {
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

struct Glyph {
    icon: Icon,
    selected: bool,
    enabled: bool,
}

#[derive(Default)]
struct State {
    key: Cell<Option<(Icon, Color)>>,
    cache: canvas::Cache,
}

impl<M> canvas::Program<M, Theme> for Glyph {
    type State = State;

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
        } else if self.icon == Icon::Apply {
            tokens.status_success_foreground1
        } else if self.icon == Icon::Close {
            tokens.status_danger_foreground1
        } else if self.selected {
            tokens.brand_foreground1
        } else {
            tokens.neutral_foreground1
        };
        let key = Some((self.icon, ink));
        if state.key.replace(key) != key {
            state.cache.clear();
        }
        vec![state.cache.draw(renderer, bounds.size(), |frame| {
            let stroke = canvas::Stroke::default()
                .with_color(ink)
                .with_width(1.6)
                .with_line_cap(canvas::LineCap::Round)
                .with_line_join(canvas::LineJoin::Round);
            frame.stroke(&self.icon.path(), stroke);
        })]
    }
}
