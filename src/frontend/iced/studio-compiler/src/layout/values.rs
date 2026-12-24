//! Checked values are shared by the static cascade and installed layouts.
//! Only the static compiler can change widget type, motion or authorization.
use super::sheet::{Rule, Sheet, fraction, length, percentage, rgba};
use super::syntax::{Result, Span};

#[derive(Debug, Clone, Copy, Default, PartialEq)]
#[allow(dead_code)]
pub enum FontRole {
    #[default]
    Primary,
    Secondary,
    Mono,
    Serif,
    Control,
}

#[derive(Debug, Clone, Copy, Default, PartialEq)]
#[allow(dead_code)]
pub enum Shadow {
    #[default]
    None,
    Small,
    Medium,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Display {
    None,
    Block,
    Inline,
    InlineBlock,
    InlineFlex,
    Flex,
    Grid,
}

#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub enum Ink {
    Secondary,
    Surface,
    Success,
    Warning,
    Primary,
    Danger,
    Card,
    CardHeader,
    CardHeaderInner,
    Modal,
    Navigation,
    Shell,
    Header,
    Backdrop,
    Sidebar,
    Workspace,
    WorkspaceHeader,
    SidebarHeader,
    Transparent,
    #[default]
    Inherit,
    Rgba([u8; 4], [u8; 4]),
    // Supplied only by the renderer, data bindings and animation sampling.
    CanvasText,
    Color([f32; 4]),
}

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

#[derive(Clone, Copy, Debug)]
pub enum Size {
    Fill,
    Shrink,
    Fixed(f32),
    Portion(u16),
    Ratio(f32),
}

#[derive(Debug, Clone, Copy)]
pub enum Overflow {
    Scroll,
    Hidden,
    Clip,
    Visible,
}

/// Only these changes may be applied at draw time.
#[derive(Debug, Clone, Copy)]
pub enum PaintChange {
    Color(Ink),
    Background(Ink),
    BorderColor(Ink),
    Opacity(f32),
}

#[derive(Debug, Clone, Copy)]
pub enum Change {
    Display(Display),
    BorderBox(bool),
    Horizontal(bool),
    Wrap(bool),
    Grow(f32),
    Shrink(f32),
    Basis(Option<f32>),
    Align(bool, bool, bool, bool),
    Justify(bool, bool, bool),
    TextAlign(bool, bool),
    Width(Size),
    Height(Size),
    MinWidth(f32),
    MinHeight(f32),
    MaxWidth(f32),
    MaxHeight(f32),
    Margin(usize, f32),
    Padding(usize, f32),
    Gap(f32, f32),
    RowGap(f32),
    ColumnGap(f32),
    ScrollWidth(f32),
    ScrollSpacing(f32),
    OverflowX(Overflow),
    OverflowY(Overflow),
    Columns(usize, f32, f32),
    EqualRows(Option<bool>),
    Stack(bool),
    Inset,
    Paint(PaintChange),
    BorderWidth(f32),
    Radius(f32),
    Shadow(Shadow),
    Font(FontRole),
    FontSize(f32),
    Weight(u16),
    LineHeight(f32),
    NoWrap(bool),
    Ellipsis(bool),
}

impl Sheet {
    pub fn changes(&self, shared: &Self, rule: &Rule) -> Result<Vec<Change>> {
        use Change::*;
        let at = &rule.at;
        let property = rule.property.as_str();
        let light = self.token(shared, &rule.value, "light", at)?;
        let dark = self.token(shared, &rule.value, "dark", at)?;
        if light != dark && !matches!(property, "color" | "background" | "border-color") {
            return Err(at.error("only paint may vary between themes"));
        }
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
                        None
                    } else {
                        Some(length(part, at)?)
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
            "gap" => match lengths(light)?.as_slice() {
                [both] => Gap(*both, *both),
                [row, column] => Gap(*row, *column),
                _ => return Err(invalid()),
            },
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
                Align(
                    light == "center",
                    light == "end",
                    light == "stretch",
                    light == "baseline",
                )
            }
            "justify-content"
                if matches!(light, "start" | "left" | "center" | "end" | "space-between") =>
            {
                Justify(light == "center", light == "end", light == "space-between")
            }
            "text-align" if matches!(light, "start" | "left" | "center" | "end" | "right") => {
                TextAlign(light == "center", matches!(light, "end" | "right"))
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
                Columns(columns, minimum, rule.min_width.unwrap_or_default())
            }
            "position" if matches!(light, "absolute" | "relative") => Stack(light == "relative"),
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
