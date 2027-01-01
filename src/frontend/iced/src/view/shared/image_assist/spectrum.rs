//! The spectrum is an unwrapped hue wheel with tints above pure hue and
//! shades below. The bottom lane slices the wheel at the exact sample S/V.
use super::{Editor, RecipeEdit, Slider};
use crate::fluent_theme::Element;
use crate::generated::{
    AnnotationColor, AnnotationColorChannel, AssistColorMember, AssistColorSelection,
};
use crate::studio::image_assist::Action;
use crate::view::shared::quad;
use iced::widget::shader;
use iced::{Event, Length, Point, Rectangle, keyboard, mouse, touch, window};

/// Fraction of the widget height occupied by the palette above the sample strip.
const PALETTE: f32 = 0.875;

/// Render the spectrum at a height of 80 logical pixels using an owned copy of the current
/// selection.
pub(super) fn view(editor: &Editor<'_>) -> Element<'static, Action> {
    iced::widget::shader(Spectrum {
        color: editor.recipe.color.clone(),
        inverted: editor.inverted,
    })
    .width(Length::Fill)
    .height(80)
    .into()
}

/// Describe the circular outer hue interval or inverted core complement, omitting disabled color
/// criteria.
pub(super) fn hue_range(color: &AssistColorSelection, inverted: bool) -> String {
    if !color.enabled {
        return String::new();
    }
    if color.swatch.saturation == 0.0 {
        return "Hue ignored".into();
    }
    // At nonzero strength the inverted interval runs the other way around
    // the circle, from the end of the upper core to the start of the lower.
    let (below, above) = if inverted {
        (color.coreminus.hue, color.coreplus.hue)
    } else {
        (color.outerminus.hue, color.outerplus.hue)
    };
    let h = color.swatch.hue;
    let span = below.min(180.0) + above.min(180.0);
    if span >= 360.0 {
        return if inverted { "No hues" } else { "All hues" }.into();
    }
    if span == 0.0 {
        return if inverted {
            format!("Except {h:.1}°")
        } else {
            format!("{h:.1}° only")
        };
    }
    let lo = (h - below.min(180.0)).rem_euclid(360.0);
    let hi = (h + above.min(180.0)).rem_euclid(360.0);
    let (start, end) = if inverted { (hi, lo) } else { (lo, hi) };
    format!("{start:.1}° → {end:.1}°")
}

/// Draws unwrapped hues with tint, shade and sample-specific saturation and brightness.
#[derive(Debug, Clone)]
struct Spectrum {
    /// Color selection copied for shading and pointer picks.
    color: AssistColorSelection,
    /// Whether matching strength is complemented in the palette.
    inverted: bool,
}

/// Retains keyboard modifiers, hue drag state and GPU resources.
#[derive(Default)]
struct State {
    /// Whether Control is held for full color sampling.
    control: bool,
    /// Whether a pointer is currently adjusting hue.
    dragging: bool,
    /// Uniform resources reused for the six-vector spectrum shader.
    resources: quad::Resources<6>,
}

impl Spectrum {
    /// Pick underlying HSV from hue degrees and normalized height, preserving sampled saturation
    /// and brightness in the lower strip.
    fn pick(&self, hue: f32, y: f32) -> RecipeEdit {
        // Choose the underlying color, never the dimming or marker drawn over it.
        let (saturation, value) = if y >= PALETTE {
            (self.color.swatch.saturation, self.color.swatch.value)
        } else {
            let t = 2.0 * y / PALETTE;
            (t.min(1.0), (2.0 - t).min(1.0))
        };
        RecipeEdit::PickColor {
            hue,
            saturation,
            value,
        }
    }
}

impl shader::Program<Action> for Spectrum {
    /// Retain spectrum input state and bindings across redraws.
    type State = State;
    /// Paint the HSV selector with six uniform vectors.
    type Primitive = quad::Painted<Self, 6>;

    /// Handle Control color picks and whole-degree hue drags, finishing on release or focus loss.
    fn update(
        &self,
        state: &mut State,
        event: &Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> Option<shader::Action<Action>> {
        let publish = |action| Some(shader::Action::publish(action).and_capture());
        let hue = |p: Point| (360.0 * (p.x - bounds.x) / bounds.width).clamp(0.0, 360.0);
        match event {
            Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)) => {
                state.control = modifiers.control();
                return None;
            }
            Event::Window(window::Event::Unfocused) => {
                state.control = false;
                return std::mem::take(&mut state.dragging)
                    .then(|| shader::Action::publish(Action::ActionsFinish));
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                let p = cursor.position_over(bounds)?;
                if state.control {
                    return publish(Action::AssistRecipe(
                        self.pick(hue(p), (p.y - bounds.y) / bounds.height),
                    ));
                }
                state.dragging = true;
            }
            Event::Mouse(mouse::Event::CursorMoved { .. })
            | Event::Touch(touch::Event::FingerMoved { .. })
                if state.dragging => {}
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerLifted { .. } | touch::Event::FingerLost { .. })
                if state.dragging =>
            {
                state.dragging = false;
                return publish(Action::ActionsFinish);
            }
            _ => return None,
        }
        let next = hue(cursor.land().position()?).round();
        if self.color.swatch.hue == next {
            return Some(shader::Action::capture());
        }
        publish(Action::ActionsChange(
            Some(Slider::Tolerance(
                AssistColorMember::Swatch,
                AnnotationColorChannel::Hue,
            )),
            next,
        ))
    }

    /// Use a crosshair while hovering or dragging the spectrum.
    fn mouse_interaction(
        &self,
        state: &State,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> mouse::Interaction {
        if state.dragging || cursor.is_over(bounds) {
            mouse::Interaction::Crosshair
        } else {
            mouse::Interaction::None
        }
    }

    /// Pair current color settings with retained GPU resources.
    fn draw(&self, state: &State, _: mouse::Cursor, _: Rectangle) -> Self::Primitive {
        quad::Painted {
            paint: self.clone(),
            resources: state.resources.clone(),
        }
    }
}

impl quad::Paint<6> for Spectrum {
    /// Name the HSV match primitive in graphics diagnostics.
    const LABEL: &'static str = "HSV match";
    /// Embed the shared spectrum vertex and fragment program.
    const SOURCE: &'static str = include_str!("spectrum.wgsl");

    /// Pack widget dimensions, scale, sample and asymmetric tolerances with enable and inversion
    /// flags.
    fn params(&self, bounds: &Rectangle, scale: f32) -> [[f32; 4]; 6] {
        let row = |c: &AnnotationColor, fourth| [c.hue, c.saturation, c.value, fourth];
        let color = &self.color;
        [
            [bounds.width, bounds.height, scale, PALETTE],
            row(&color.swatch, u8::from(color.enabled) as f32),
            row(&color.coreminus, u8::from(self.inverted) as f32),
            row(&color.coreplus, 0.0),
            row(&color.outerminus, 0.0),
            row(&color.outerplus, 0.0),
        ]
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn spectrum() -> Spectrum {
        let hsv = |hue, saturation, value| AnnotationColor {
            hue,
            saturation,
            value,
        };
        Spectrum {
            color: AssistColorSelection {
                enabled: true,
                swatch: hsv(350.0, 0.8, 0.1),
                coreminus: hsv(10.0, 0.1, 0.0),
                coreplus: hsv(5.0, 0.0, 0.1),
                outerminus: hsv(50.0, 0.3, 0.2),
                outerplus: hsv(35.0, 0.4, 0.3),
            },
            inverted: false,
        }
    }

    #[test]
    fn spectrum_picks_tints_pure_hues_shades_and_the_sample_lane() {
        let map = spectrum();
        for (y, saturation, value) in [
            (0.0, 0.0, 1.0),
            (PALETTE * 0.25, 0.5, 1.0),
            (PALETTE * 0.5, 1.0, 1.0),
            (PALETTE * 0.75, 1.0, 0.5),
            (PALETTE, 0.8, 0.1),
        ] {
            assert_eq!(
                map.pick(350.0, y),
                RecipeEdit::PickColor {
                    hue: 350.0,
                    saturation,
                    value
                }
            );
        }
    }

    #[test]
    fn hue_limits_wrap_invert_and_ignore_neutral_samples() {
        let mut color = spectrum().color;
        assert_eq!(hue_range(&color, false), "300.0° → 25.0°");
        assert_eq!(hue_range(&color, true), "355.0° → 340.0°");
        color.swatch.hue = 5.0;
        color.outerminus.hue = 360.0;
        color.outerplus.hue = 0.0;
        assert_eq!(hue_range(&color, false), "185.0° → 5.0°");
        color.swatch.saturation = 0.0;
        assert_eq!(hue_range(&color, false), "Hue ignored");
        color.enabled = false;
        assert!(hue_range(&color, false).is_empty());
    }
}
