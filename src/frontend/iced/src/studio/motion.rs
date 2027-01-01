//! Typed keyframes emitted by the site compiler. A widget owns elapsed time.
//! Only its paint operation sees the interpolated value.
use super::local::scoped;
use super::style::Palette;
use super::{Paint, Style};
use crate::fluent_theme::Theme;
use crate::generated::FeatureId;
use iced::time::Instant;
use std::cell::Cell;

pub(super) use crate::view::shared::effect::Effect;

/// Timing curve applied within each interval of an animation.
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) enum Easing {
    /// Advance proportionally to elapsed time.
    Linear,
    /// Use the CSS ease curve for a quick rise and gradual finish.
    Ease,
    /// Use the symmetric CSS curve with gradual acceleration and deceleration.
    EaseInOut,
}

impl Easing {
    /// Map normalized progress through the selected cubic Bézier timing function or a linear pass.
    fn at(self, progress: f32) -> f32 {
        // CSS timing functions parameterize both axes of a cubic Bézier.
        // These two curves have positive x derivatives everywhere.
        let (x1, x2, y1) = match self {
            Self::Linear => return progress,
            Self::Ease => (0.25, 0.25, 0.1),
            Self::EaseInOut => (0.42, 0.58, 0.0),
        };
        let mut t = progress;
        for _ in 0..5 {
            let s = 1.0 - t;
            let x = t * (3.0 * s * (x1 * s + x2 * t) + t * t);
            let dx = 3.0 * (s * s * x1 + 2.0 * s * t * (x2 - x1) + t * t * (1.0 - x2));
            t = (t - (x - progress) / dx).clamp(0.0, 1.0);
        }
        let s = 1.0 - t;
        t * (3.0 * s * (y1 * s + t) + t * t)
    }
}

/// One interpolated animation property at a normalized stop.
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) enum Keyframe {
    /// Drive the phase of a progress effect.
    Phase(
        /// Phase value sampled by the effect renderer.
        f32,
    ),
    /// Adjust the painted element's opacity.
    Opacity(
        /// Opacity multiplier at this stop.
        f32,
    ),
    /// Animate the foreground paint.
    Color(
        /// Text or foreground paint resolved against the draw theme.
        Paint,
    ),
    /// Animate the fill behind the content.
    Background(
        /// Background paint at the current stop.
        Paint,
    ),
}

/// Compiled keyframe sequence and timing policy for one property.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct Animation {
    /// Length of a single animation cycle in milliseconds.
    pub(super) duration_ms: u32,
    /// Curve applied separately between adjacent keyframes.
    pub(super) easing: Easing,
    /// Whether progress wraps at the end of each cycle.
    pub(super) repeat: bool,
    /// Ordered normalized offsets and typed values defining the animation.
    pub(super) frames: &'static [(f32, Keyframe)],
}

impl Animation {
    /// Interpolate the enclosing keyframe interval using the active theme and timing curve.
    fn sample(self, progress: f32, theme: &Theme) -> Keyframe {
        let next = self
            .frames
            .partition_point(|(offset, _)| *offset < progress)
            .max(1);
        let (start, from) = self.frames[next - 1];
        let (end, to) = self.frames[next];
        if progress == start {
            return from;
        }
        if progress == end {
            return to;
        }
        let t = self.easing.at((progress - start) / (end - start));
        let mix = |a: Paint, b: Paint| {
            // The compiler rejects inherited stops. Keep a missing theme role
            // as inherited paint if the theme cannot supply a concrete color.
            match (a.color(theme), b.color(theme)) {
                (Some(a), Some(b)) => Paint::dynamic(a.mix(b, t)),
                _ => Paint::Inherit,
            }
        };
        match (from, to) {
            (Keyframe::Phase(a), Keyframe::Phase(b)) => Keyframe::Phase(a + (b - a) * t),
            (Keyframe::Opacity(a), Keyframe::Opacity(b)) => Keyframe::Opacity(a + (b - a) * t),
            (Keyframe::Color(a), Keyframe::Color(b)) => Keyframe::Color(mix(a, b)),
            (Keyframe::Background(a), Keyframe::Background(b)) => Keyframe::Background(mix(a, b)),
            _ => unreachable!("the compiler validates the keyframe property"),
        }
    }
}

/// Widget-local clock tracking the installed animation and normalized progress.
#[derive(Default)]
pub(crate) struct Clock {
    /// Animation currently driving the widget, if any.
    animation: Option<Animation>,
    /// Time of the first visible redraw after installing the animation.
    origin: Option<Instant>,
    /// Normalized position within the current cycle.
    progress: f32,
}

impl Clock {
    /// Reset timing only when the assigned animation changes.
    pub(crate) fn reconcile(&mut self, animation: Option<Animation>) {
        if self.animation != animation {
            *self = Self {
                animation,
                ..Default::default()
            };
        }
    }

    /// Advance visible animation and request another frame only during ongoing playback without a
    /// fixed inspector sample.
    pub(crate) fn redraw(&mut self, visible: bool, now: Instant) -> bool {
        let Some(animation) = self.animation.filter(|_| visible) else {
            return false;
        };
        let origin = *self.origin.get_or_insert(now);
        let sample = crate::gui_inspector::parity::elapsed();
        let elapsed = sample.unwrap_or_else(|| now.saturating_duration_since(origin));
        let cycles = elapsed.as_secs_f64() / (f64::from(animation.duration_ms) / 1000.0);
        self.progress = if animation.repeat {
            cycles.fract()
        } else {
            cycles.min(1.0)
        } as f32;
        sample.is_none() && (animation.repeat || cycles < 1.0)
    }

    /// Draw with the interpolated keyframe and return its phase, or zero for other effects.
    pub(crate) fn paint(&self, theme: &Theme, draw: impl FnOnce()) -> f32 {
        let Some(animation) = self.animation else {
            draw();
            return 0.0;
        };
        let frame = animation.sample(self.progress, theme);
        scoped(&PAINT, Some(frame), draw);
        match frame {
            Keyframe::Phase(phase) => phase,
            _ => 0.0,
        }
    }
}

// Capture this page's redraw policy when constructing an element. Independent
// overlays and later responsive rebuilds cannot change an installed policy.
thread_local! {
    //// Page-local permission to schedule continuous redraws.
    static CONTINUOUS: Cell<bool> = const { Cell::new(true) };
    //// Active interpolated paint scoped to the current draw callback.
    static PAINT: Cell<Option<Keyframe>> = const { Cell::new(None) };
}

/// Build a feature with continuous redraws disabled for Live.
pub(crate) fn page<R>(feature: FeatureId, build: impl FnOnce() -> R) -> R {
    scoped(&CONTINUOUS, feature != FeatureId::Live, build)
}

/// Preserve the page's redraw policy across responsive element rebuilds.
pub(crate) fn capture<T>(build: impl Fn(iced::Size) -> T) -> impl Fn(iced::Size) -> T {
    let continuous = CONTINUOUS.get();
    move |size| scoped(&CONTINUOUS, continuous, || build(size))
}

impl Palette {
    /// Apply the current paint or opacity override only to animated palettes.
    pub(super) fn at_frame(mut self, animated: bool) -> Self {
        if animated {
            match PAINT.get() {
                Some(Keyframe::Color(value)) => self.color = value,
                Some(Keyframe::Background(value)) => self.background = value,
                Some(Keyframe::Opacity(value)) => self.opacity = value,
                _ => {}
            }
        }
        self
    }
}

impl Effect {
    /// Capture redraw policy, border geometry and eligible animation from a resolved style.
    pub(super) fn new(style: Style) -> Self {
        Self {
            continuous: CONTINUOUS.get(),
            progress_border: style.progress_border,
            width: style.effect_width,
            radius: if style.decoration.radius >= 0.0 {
                style.decoration.radius
            } else {
                crate::fluent_theme::control_radius()
            },
            animation: style.animation.filter(|animation| {
                style.progress_border || !matches!(animation.frames[0].1, Keyframe::Phase(_))
            }),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced::Color;
    use iced::time::Duration;

    #[test]
    fn responsive_surfaces_retain_their_admitted_redraw_policy() {
        let build = page(FeatureId::Live, || {
            capture(|_| Effect::new(Style::default()))
        });
        assert!(!build(iced::Size::ZERO).continuous);
        assert!(Effect::new(Style::default()).continuous);
        page(FeatureId::Live, || {
            let restored = page(FeatureId::Predict, || {
                assert!(Effect::new(Style::default()).continuous);
                build(iced::Size::ZERO)
            });
            assert!(!restored.continuous);
            assert!(!Effect::new(Style::default()).continuous);
        });
    }

    #[test]
    fn a_failed_nested_paint_restores_the_enclosing_frame() {
        let outer = Some(Keyframe::Opacity(0.625));
        scoped(&PAINT, outer, || {
            let outcome = std::panic::catch_unwind(|| {
                scoped(&PAINT, Some(Keyframe::Opacity(0.25)), || {
                    assert_eq!(PAINT.get(), Some(Keyframe::Opacity(0.25)));
                    panic!("draw interrupted");
                });
            });
            assert!(outcome.is_err());
            assert_eq!(PAINT.get(), outer);
        });
        assert_eq!(PAINT.get(), None);
    }

    #[test]
    fn authored_offsets_and_curve_apply_to_each_interval_then_stop() {
        let mut clock = Clock::default();
        let now = Instant::now();
        let theme = crate::fluent_theme::app_theme(false);
        let animation = Animation {
            duration_ms: 800,
            easing: Easing::EaseInOut,
            repeat: false,
            frames: &[
                (0.0, Keyframe::Phase(0.0)),
                (0.25, Keyframe::Phase(1.0)),
                (1.0, Keyframe::Phase(0.0)),
            ],
        };
        clock.reconcile(Some(animation));
        assert!(!clock.redraw(false, now));
        assert!(clock.origin.is_none());
        for (ms, expected) in [
            (0, 0.0),
            (100, 0.5),
            (200, 1.0),
            (500, 0.5),
            (800, 0.0),
            (900, 0.0),
        ] {
            clock.reconcile(Some(animation));
            assert_eq!(
                clock.redraw(true, now + Duration::from_millis(ms)),
                ms < 800
            );
            assert!((clock.paint(&theme, || {}) - expected).abs() < 1e-6);
        }
        assert!((Easing::Ease.at(0.5) - 0.8024).abs() < 0.0001);
        clock.reconcile(None);
        assert!(clock.origin.is_none());
        assert!(!clock.redraw(true, now));
    }

    #[test]
    fn color_stops_follow_the_draw_theme_across_intervals() {
        let style = Style {
            animation: Some(Animation {
                duration_ms: 1000,
                easing: Easing::Linear,
                repeat: false,
                frames: &[
                    (0.0, Keyframe::Color(Paint::Rgba([0, 0, 0, 255], [255; 4]))),
                    (0.5, Keyframe::Color(Paint::Primary)),
                    (1.0, Keyframe::Color(Paint::Transparent)),
                ],
            }),
            ..Style::default()
        };
        let text = style.text_paint().unwrap();
        let mut clock = Clock::default();
        let origin = Instant::now();
        clock.reconcile(Effect::new(style).animation);
        for ms in [0, 250, 500, 750, 1000] {
            assert_eq!(
                clock.redraw(true, origin + Duration::from_millis(ms)),
                ms < 1000
            );
            for dark in [false, true] {
                let theme = crate::fluent_theme::app_theme(dark);
                let start = if dark { Color::WHITE } else { Color::BLACK };
                let primary = theme.tokens().brand_foreground1;
                let expected = match ms {
                    0 => start,
                    250 => start.mix(primary, 0.5),
                    500 => primary,
                    750 => primary.mix(Color::TRANSPARENT, 0.5),
                    _ => Color::TRANSPARENT,
                };
                clock.paint(&theme, || assert_eq!(text(&theme).color, Some(expected)));
                assert_eq!(text(&theme).color, None);
            }
        }
    }

    #[test]
    fn interpolated_paint_is_local_and_nested_draws_restore_the_parent() {
        const BLACK: Paint = Paint::dynamic(Color::BLACK);
        const WHITE: Paint = Paint::dynamic(Color::WHITE);
        let theme = crate::fluent_theme::app_theme(false);
        let now = Instant::now();
        let fade = Animation {
            duration_ms: 1000,
            repeat: true,
            easing: Easing::Linear,
            frames: &[(0.0, Keyframe::Opacity(0.0)), (1.0, Keyframe::Opacity(1.0))],
        };
        let parent = Style {
            animation: Some(fade),
            ..Style::default()
        };
        let child = Style {
            animation: Some(Animation {
                frames: &[
                    (0.0, Keyframe::Background(BLACK)),
                    (1.0, Keyframe::Background(WHITE)),
                ],
                ..fade
            }),
            ..Style::default()
        };
        let sample = |style: Style| {
            let mut clock = Clock::default();
            clock.reconcile(style.animation);
            assert!(clock.redraw(true, now));
            assert!(clock.redraw(true, now + Duration::from_millis(500)));
            clock
        };
        let frame = |style: Style| style.paint.at_frame(style.animation.is_some());
        let panel = child.container_paint();
        sample(parent).paint(&theme, || {
            assert_eq!(frame(parent).opacity, 0.5);
            assert_eq!(frame(Style::default()).opacity, 1.0);
            sample(child).paint(&theme, || {
                assert_eq!(frame(child).opacity, 1.0);
                let mixed = Color::BLACK.mix(Color::WHITE, 0.5);
                assert_eq!(frame(child).background, Paint::dynamic(mixed));
                assert_eq!(panel(&theme).background, Some(mixed.into()));
            });
            assert_eq!(frame(parent).opacity, 0.5);
        });
        assert_eq!(frame(parent).opacity, 1.0);
        assert_eq!(frame(child).background, Paint::Inherit);
        assert_eq!(panel(&theme).background, None);
    }
}
