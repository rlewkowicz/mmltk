//! The renderer and compiler admit the same properties for each primitive.
use super::sheet::{Selector, State};
use super::syntax::{Result, Span};

/// Choose the style and label restrictions of an input primitive.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum InputKind {
    /// An independent boolean choice with its own caption.
    Checkbox,
    /// A labelled option within a mutually exclusive selection.
    Radio,
    /// A control for entering free-form text.
    Text,
    /// An editable numeric value whose constraints influence accepted properties.
    Number,
    /// A value chosen along a bounded slider track.
    Range,
}

impl InputKind {
    /// Return true for checkbox and radio inputs that include a label.
    pub fn labelled(self) -> bool {
        matches!(self, Self::Checkbox | Self::Radio)
    }
}

/// Capture the capabilities needed to validate a style against a compiled element or layout
/// wrapper.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct Target<'a> {
    /// Borrowed primitive tag controlling the available style vocabulary.
    pub tag: &'a str,
    /// Specific input mode, absent for other elements.
    pub input: Option<InputKind>,
    /// A declared title makes tooltip styling available on eligible elements.
    pub titled: bool,
    /// Apply the restricted styling rules for an interaction surface.
    pub interaction: bool,
    /// A bound field or explicit change constraint disallows padding overrides on number inputs.
    pub constrained: bool,
    /// Allow a passive decoration to be hidden, including zero-sized images.
    pub decorative: bool,
}

impl Target<'_> {
    /// Validate a property, value and selector against this target and locate incompatibilities at
    /// the original declaration.
    pub fn compatible(
        self,
        property: &str,
        value: &str,
        selector: &Selector,
        at: &Span,
    ) -> Result<()> {
        let tag = self.tag;
        let width = matches!(property, "width" | "min-width" | "max-width");
        let supported = match tag {
            "button" if self.interaction && !selector.states.is_empty() => false,
            _ if property == "appearance" => {
                matches!(tag, "button" | "input" | "select" | "hr" | "progress")
            }
            _ if property.starts_with("margin")
                || matches!(
                    property,
                    "box-sizing" | "flex" | "flex-grow" | "flex-shrink" | "flex-basis"
                ) =>
            {
                true
            }
            _ if property.starts_with("tooltip-") => self.titled && !self.interaction,
            _ if matches!(property, "effect" | "animation") => true,
            "div" => !matches!(property, "text-overflow" | "box-size"),
            "img" => {
                property == "color"
                    || (self.decorative
                        && matches!(property, "width" | "height")
                        && matches!(value, "0" | "0px"))
            }
            "progress" => width || matches!(property, "height" | "min-height" | "max-height"),
            "button" if self.interaction => {
                matches!(
                    property,
                    "width"
                        | "height"
                        | "min-height"
                        | "min-width"
                        | "max-width"
                        | "max-height"
                        | "padding"
                        | "justify-content"
                        | "align-items"
                        | "text-align"
                        | "font-size"
                        | "line-height"
                        | "font-weight"
                        | "font-family"
                        | "white-space"
                )
            }
            "button" => {
                !matches!(
                    property,
                    "position" | "inset" | "text-overflow" | "visibility" | "box-size"
                ) && !(property.starts_with("overflow") && value == "auto")
            }
            "span" | "label" | "h2" | "h3" => {
                property == "display"
                    || width
                    || matches!(
                        property,
                        "height"
                            | "min-height"
                            | "max-height"
                            | "align-items"
                            | "color"
                            | "opacity"
                            | "text-align"
                            | "font-size"
                            | "font-weight"
                            | "font-family"
                            | "line-height"
                            | "white-space"
                            | "user-select"
                            | "text-overflow"
                    )
            }
            "select" => width || property.starts_with("padding"),
            "input" => {
                width
                    || (matches!(property, "color" | "gap" | "box-size")
                        && self.input == Some(InputKind::Checkbox))
                    || (property == "font-size" && self.input.is_some_and(InputKind::labelled))
                    || (property.starts_with("padding")
                        && (matches!(self.input, Some(InputKind::Checkbox | InputKind::Text))
                            || (self.input == Some(InputKind::Number) && !self.constrained)))
            }
            "hr" => width || property.starts_with("padding"),
            _ => false,
        };
        if !supported {
            return Err(at.error(format!("incompatible property '{property}' on <{tag}>")));
        }
        if tag != "button" && selector.draw_mask() != 0 {
            return Err(at.error(format!(
                "pointer and focus states require a button, found <{tag}>"
            )));
        }
        for &state in &selector.states {
            if (state == State::Selected && !matches!(tag, "button" | "img"))
                || (state == State::Disabled
                    && !matches!(tag, "button" | "input" | "select" | "img"))
            {
                return Err(at.error(format!("incompatible state ':{}' on <{tag}>", state.name())));
            }
        }
        Ok(())
    }
}
