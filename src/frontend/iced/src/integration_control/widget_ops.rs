//! Real widget discovery, visibility and input operations.
#[cfg(target_arch = "wasm32")]
use crate::integration_control::probe::scenario_output;
use crate::integration_control::{Driver, Message, reporting};
#[cfg(target_arch = "wasm32")]
use crate::integration_control::{
    click_after_surface_draw_js, click_js, paste_number_js, replace_number_js, wheel_js,
};
use crate::message::Message as RootMessage;
use crate::view::shared::scroll::reveal_measured;
pub(super) use crate::view::shared::scroll::{ControlBounds, measure_control};
#[cfg(test)]
use crate::view::shared::scroll::{FindControl, reveal_axis};
use iced::widget::operation::RelativeOffset;
use iced::{Rectangle, Task};
pub(super) fn locate(control: String, generation: u64) -> Task<RootMessage> {
    measure_control(control.clone().into()).map(move |bounds| {
        RootMessage::Integration(Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::Located {
                control: control.clone(),
                bounds: bounds.map_or_else(Rectangle::default, |bounds| bounds.target),
            }),
        })
    })
}

#[derive(Debug, Clone, Copy)]
pub(super) enum AnnotationReveal {
    Control,
    Tail {
        count: usize,
        narrow: bool,
    },
    Geometry,
    Source {
        extent: [f32; 2],
        region: Rectangle,
        margin: f32,
    },
}

pub(super) fn contains_rectangle(outer: Rectangle, inner: Rectangle) -> bool {
    outer.width > 0.0
        && outer.height > 0.0
        && inner.width > 0.0
        && inner.height > 0.0
        && inner.x >= outer.x - 0.01
        && inner.y >= outer.y - 0.01
        && inner.x + inner.width <= outer.x + outer.width + 0.01
        && inner.y + inner.height <= outer.y + outer.height + 0.01
}

impl ControlBounds {
    pub(super) fn requested(&self, reveal: AnnotationReveal) -> Option<Rectangle> {
        if self.root.width <= 0.0
            || self.root.height <= 0.0
            || self.target.width <= 0.0
            || self.target.height <= 0.0
        {
            return None;
        }
        Some(match reveal {
            AnnotationReveal::Control | AnnotationReveal::Tail { .. } => self.target,
            // Metadata-only inspection has no click or pixel sample.
            AnnotationReveal::Geometry => Rectangle {
                width: 1.0,
                height: 1.0,
                ..self.target
            },
            AnnotationReveal::Source {
                extent,
                region,
                margin,
            } => {
                if extent[0] <= 0.0 || extent[1] <= 0.0 {
                    return None;
                }
                let scale = (self.target.width / extent[0]).min(self.target.height / extent[1]);
                Rectangle {
                    x: self.target.x
                        + (self.target.width - extent[0] * scale) * 0.5
                        + region.x * scale
                        - margin,
                    y: self.target.y
                        + (self.target.height - extent[1] * scale) * 0.5
                        + region.y * scale
                        - margin,
                    width: region.width * scale + 2.0 * margin,
                    height: region.height * scale + 2.0 * margin,
                }
            }
        })
    }
}

pub(super) fn scroll_control_into_view(
    control: String,
    reveal: AnnotationReveal,
) -> Task<RootMessage> {
    measure_control(control.clone().into()).and_then(move |bounds| {
        reveal_measured(control.clone().into(), &bounds, move |bounds| {
            bounds.requested(reveal)
        })
    })
}

/// Release a located control only after the browser can draw the scrolled tree.
/// Keeping its location request pending prevents a microtask-only reveal loop.
pub(super) fn after_presentation<T: iced_runtime::futures::MaybeSend + 'static>(
    message: T,
) -> Task<T> {
    #[cfg(target_arch = "wasm32")]
    {
        let (send, receive) = iced::futures::channel::oneshot::channel();
        let completed = wasm_bindgen::closure::Closure::once_into_js(move |outcome: String| {
            if outcome == "observed" {
                let _ = send.send(());
            }
        });
        crate::integration_control::presentation_settled_js(&completed);
        Task::future(async move { receive.await.ok().map(|()| message) }).and_then(Task::done)
    }
    #[cfg(not(target_arch = "wasm32"))]
    {
        Task::done(message)
    }
}

fn report_reveal_bounds(
    control: &str,
    before: Option<&ControlBounds>,
    after: Option<&ControlBounds>,
) {
    reporting::emit(|sink| {
        for (stage, measurement) in [("before", before), ("after", after)] {
            let record = |detail: &str, rectangle: Rectangle| {
                sink.record(
                    "integration.reveal_bounds",
                    control,
                    &format!("{stage}-{detail}"),
                    [
                        f64::from(rectangle.x),
                        f64::from(rectangle.y),
                        f64::from(rectangle.width),
                        f64::from(rectangle.height),
                    ],
                );
            };
            if let Some(measurement) = measurement {
                record("root", measurement.root);
                record("target", measurement.target);
                for (depth, pane) in measurement.ancestors.iter().enumerate() {
                    let id = pane
                        .id
                        .as_ref()
                        .map(ToString::to_string)
                        .unwrap_or_else(|| "anonymous".into());
                    record(&format!("clip-{depth}-{id}"), pane.bounds);
                }
            } else {
                sink.record(
                    "integration.reveal_bounds",
                    control,
                    &format!("{stage}-absent"),
                    [0.0; 4],
                );
            }
        }
    });
}

pub(super) fn reveal_control(
    control: String,
    generation: u64,
    reveal: AnnotationReveal,
) -> Task<RootMessage> {
    measure_control(control.clone().into()).then(move |before| {
        let control = control.clone();
        let scroll = before.as_ref().map_or_else(Task::none, |bounds| {
            reveal_measured(control.clone().into(), bounds, move |current| {
                current.requested(reveal)
            })
        });
        scroll.chain(measure_control(control.clone().into()).map(move |after| {
            let bounds = after.as_ref();
            let viewport = bounds.and_then(ControlBounds::viewport);
            let verified = bounds.is_some_and(|bounds| {
                bounds.visible().is_some()
                    && viewport.zip(bounds.requested(reveal)).is_some_and(
                        // Scroll offsets round to logical pixels even at the
                        // end of a fractional-height list. Account for that
                        // half-pixel quantization when checking layout bounds.
                        |(viewport, requested)| contains_rectangle(viewport.expand(0.5), requested),
                    )
            });
            let tail_verified = if let AnnotationReveal::Tail { count, narrow } = reveal {
                let offscreen_gap = before.as_ref().and_then(|bounds| {
                    let clip = bounds
                        .ancestors
                        .last()
                        .map(|pane| pane.bounds)
                        .or_else(|| bounds.viewport())?;
                    Some(bounds.target.y - clip.y - clip.height)
                });
                if let (Some(gap), Some(viewport), Some(bounds)) = (
                    offscreen_gap.filter(|gap| *gap > 0.0 && count >= 32 && verified),
                    viewport,
                    bounds,
                ) {
                    reporting::emit(|sink| {
                        sink.record(
                            "integration.annotation_tail",
                            &control,
                            if narrow { "narrow" } else { "wide" },
                            [
                                count as f64,
                                f64::from(gap),
                                f64::from(bounds.target.y - viewport.y),
                                f64::from(
                                    viewport.y + viewport.height
                                        - bounds.target.y
                                        - bounds.target.height,
                                ),
                            ],
                        )
                    });
                    true
                } else {
                    false
                }
            } else {
                true
            };
            if !verified || !tail_verified {
                report_reveal_bounds(&control, before.as_ref(), bounds);
            }
            RootMessage::Integration(Message::Scoped {
                generation,
                receipt: None,
                message: Box::new(Message::Located {
                    control: control.clone(),
                    // Source conversion always retains full surface geometry.
                    bounds: bounds
                        .filter(|_| verified && tail_verified)
                        .map_or_else(Rectangle::default, |bounds| bounds.target),
                }),
            })
        }))
    })
}

#[cfg(target_arch = "wasm32")]
pub(super) fn click(bounds: Rectangle) -> bool {
    click_js(
        f64::from(bounds.x + bounds.width * 0.5),
        f64::from(bounds.y + bounds.height * 0.5),
    ) == 1
}

#[cfg(target_arch = "wasm32")]
pub(super) fn click_after_surface_draw(
    bounds: Rectangle,
    control: &str,
    source_revision: u64,
    allow_newer: bool,
) -> bool {
    click_after_surface_draw_js(
        f64::from(bounds.x + bounds.width * 0.5),
        f64::from(bounds.y + bounds.height * 0.5),
        control,
        source_revision,
        allow_newer,
    ) == 1
}

/// Distance along the actual Iced Tab cycle. Its extra stop is the
/// unfocused state between the last and first eligible controls.
struct TabDistance {
    target: iced::widget::Id,
    count: i32,
    target_stop: Option<i32>,
    focused: i32,
}
impl iced::advanced::widget::Operation<Option<i32>> for TabDistance {
    fn traverse(
        &mut self,
        visit: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<Option<i32>>),
    ) {
        visit(self);
    }
    fn focusable(
        &mut self,
        id: Option<&iced::widget::Id>,
        _: Rectangle,
        state: &mut dyn iced::advanced::widget::operation::Focusable,
    ) {
        self.count += 1;
        if id == Some(&self.target) {
            self.target_stop = Some(self.count);
        }
        if state.is_focused() {
            self.focused = self.count;
        }
    }
    fn finish(&self) -> iced::advanced::widget::operation::Outcome<Option<i32>> {
        let stops = self.count + 1;
        iced::advanced::widget::operation::Outcome::Some(self.target_stop.map(|target| {
            let forward = (target - self.focused).rem_euclid(stops);
            if forward > stops / 2 {
                forward - stops
            } else {
                forward
            }
        }))
    }
}

fn tab_distance(target: String) -> Task<Option<i32>> {
    iced::advanced::widget::operate(TabDistance {
        target: target.into(),
        count: 0,
        target_stop: None,
        focused: 0,
    })
}

#[cfg(target_arch = "wasm32")]
async fn browser_keys(steps: i32, activate: bool, space: bool, generation: u64) -> bool {
    if generation != super::probe::observer_generation() {
        return false;
    }
    let (send, receive) = iced::futures::channel::oneshot::channel();
    let completion = wasm_bindgen::closure::Closure::once_into_js(move |delivered: bool| {
        let _ = send.send(delivered);
    });
    super::workflow_keys_js(steps, activate, space, &completion);
    receive.await.unwrap_or(false)
}
#[cfg(not(target_arch = "wasm32"))]
async fn browser_keys(_: i32, _: bool, _: bool, _: u64) -> bool {
    false
}

/// Reveal/locate has already succeeded. Verify focus after real traversal,
/// before sending the activation to the canvas with the pointer parked away.
pub(super) fn activate_with_keyboard(
    control: String,
    space: bool,
    generation: u64,
) -> Task<RootMessage> {
    tab_distance(control.clone())
        .then(move |distance| {
            let Some(steps) = distance else {
                return Task::done(false);
            };
            let target = control.clone();
            Task::future(browser_keys(steps, false, space, generation)).then(move |delivered| {
                if !delivered {
                    return Task::done(false);
                }
                tab_distance(target.clone()).then(move |remaining| {
                    if remaining != Some(0) {
                        return Task::done(false);
                    }
                    Task::future(browser_keys(0, true, space, generation))
                })
            })
        })
        .map(move |success| {
            RootMessage::Integration(Message::Scoped {
                generation,
                receipt: None,
                message: Box::new(Message::KeyboardActivated(success)),
            })
        })
}

pub(super) fn gallery_slot_bounds(
    bounds: Rectangle,
    columns: u32,
    slot: u32,
    clipped_top: f32,
) -> Rectangle {
    let columns = columns.max(1);
    let card_extent = bounds.width / columns as f32;
    Rectangle {
        x: bounds.x + (slot % columns) as f32 * card_extent,
        y: bounds.y - clipped_top + (slot / columns) as f32 * card_extent,
        width: card_extent,
        height: card_extent,
    }
}

#[cfg(target_arch = "wasm32")]
pub(super) fn click_number_edge(bounds: Rectangle, upper: bool) -> bool {
    click_js(
        f64::from(bounds.x + bounds.width - 2.0),
        f64::from(bounds.y + if upper { 2.0 } else { bounds.height - 2.0 }),
    ) == 1
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn click_number_edge(_bounds: Rectangle, _upper: bool) -> bool {
    false
}

/// Deliver chart input through the ordinary browser pointer route and let Iced
/// render the resulting tree before the acceptance driver observes its view.
pub(super) fn chart_input(bounds: Option<Rectangle>, pan: bool) -> bool {
    #[cfg(target_arch = "wasm32")]
    {
        let Some(mut output) = scenario_output() else {
            return false;
        };
        output.receipt = None;
        let completed = wasm_bindgen::closure::Closure::once_into_js(move |outcome: String| {
            output.send(Message::ChartInputDelivered(outcome == "observed"));
        });
        if let Some(bounds) = bounds {
            crate::integration_control::chart_input_js(
                bounds.x as f64,
                bounds.y as f64,
                bounds.width as f64,
                bounds.height as f64,
                pan,
                &completed,
            ) == 1
        } else {
            crate::integration_control::presentation_settled_js(&completed);
            true
        }
    }
    #[cfg(not(target_arch = "wasm32"))]
    {
        let _ = (bounds, pan);
        false
    }
}

/// Exercise page scrolling in the grid or cursor zoom inside the expanded plot.
pub(super) fn chart_wheel(bounds: Rectangle, index: u8, scale: f32, expanded: bool) -> bool {
    #[cfg(target_arch = "wasm32")]
    {
        let x = bounds.x
            + if expanded {
                bounds.width * 0.6
            } else {
                match index % 3 {
                    0 => bounds.width * 0.7,
                    1 => 10.0 * scale,
                    _ => 100.0 * scale,
                }
            };
        let y = bounds.y
            + if expanded {
                bounds.height * 0.6
            } else {
                42.0 * scale
            };
        let pixels = index < 3;
        wheel_js(
            x as f64,
            y as f64,
            if pixels { 8.0 } else { 0.25 },
            index % 2 == 1,
            pixels,
        ) == 1
    }
    #[cfg(not(target_arch = "wasm32"))]
    {
        let _ = (bounds, index, scale, expanded);
        false
    }
}

#[cfg(target_arch = "wasm32")]
pub(super) fn wheel_number_input(bounds: Rectangle) -> bool {
    wheel_js(
        f64::from(bounds.x + bounds.width * 0.5),
        f64::from(bounds.y + bounds.height * 0.5),
        -96.0,
        false,
        true,
    ) == 1
}

#[cfg(target_arch = "wasm32")]
pub(super) fn replace_number_input(
    bounds: Rectangle,
    value: &str,
    selection_length: usize,
) -> bool {
    dispatch_number_input(
        bounds,
        value,
        selection_length,
        &wasm_bindgen::JsValue::UNDEFINED,
    )
}

#[cfg(target_arch = "wasm32")]
pub(super) fn replace_number_input_then(
    bounds: Rectangle,
    value: &str,
    selection_length: usize,
    message: impl FnOnce(bool) -> Message + 'static,
) -> bool {
    let Some(mut output) = scenario_output() else {
        return false;
    };
    output.receipt = None;
    let completed = wasm_bindgen::closure::Closure::once_into_js(move |delivered: bool| {
        output.send(message(delivered));
    });
    dispatch_number_input(bounds, value, selection_length, &completed)
}

#[cfg(target_arch = "wasm32")]
fn dispatch_number_input(
    bounds: Rectangle,
    value: &str,
    selection_length: usize,
    completed: &wasm_bindgen::JsValue,
) -> bool {
    let Ok(selection_length) = u32::try_from(selection_length) else {
        return false;
    };
    replace_number_js(
        f64::from(bounds.x + bounds.width * 0.5),
        f64::from(bounds.y + bounds.height * 0.5),
        value,
        selection_length,
        completed,
        0,
    ) == 1
}

#[cfg(target_arch = "wasm32")]
pub(super) fn paste_number_input(bounds: Rectangle) -> bool {
    let Some(mut output) = scenario_output() else {
        return false;
    };
    let completed = wasm_bindgen::closure::Closure::once_into_js(move |delivered: bool| {
        output.send(Message::NumberPasteDelivered(delivered));
    });
    paste_number_js(
        f64::from(bounds.x + bounds.width * 0.5),
        f64::from(bounds.y + bounds.height * 0.5),
        &completed,
    ) == 1
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn paste_number_input(_bounds: Rectangle) -> bool {
    false
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn replace_number_input(
    _bounds: Rectangle,
    _value: &str,
    _selection_length: usize,
) -> bool {
    false
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn wheel_number_input(_bounds: Rectangle) -> bool {
    false
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn click(_bounds: Rectangle) -> bool {
    false
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn click_after_surface_draw(
    _bounds: Rectangle,
    _control: &str,
    _source_revision: u64,
    _allow_newer: bool,
) -> bool {
    false
}

/// Mutable observations owned by this scenario or mechanism.
#[derive(Default)]
pub(super) struct RevealState {
    location_pending: bool,
    numeric_replacement: String,
}

impl RevealState {
    pub(super) fn arm_revealed(
        &mut self,
        driver: &Driver,
        control: impl Into<String>,
    ) -> Task<RootMessage> {
        if !self.begin_location() {
            return Task::none();
        }
        // The preceding input can still be queued when the driver advances.
        // Measure the resulting tree, then present any scrolling before input.
        let control = control.into();
        let generation = driver.generation;
        after_presentation(())
            .then(move |()| reveal_control(control.clone(), generation, AnnotationReveal::Control))
            .then(after_presentation)
    }

    pub(super) fn arm_gallery_option(
        &mut self,
        driver: &Driver,
        id: &'static str,
    ) -> Task<RootMessage> {
        if !self.begin_location() {
            return Task::none();
        }
        let generation = driver.generation;
        let scale = driver.input_scale;
        let marker = crate::view::explore::AUGMENTATION_TOGGLE_ID;
        let toggle = crate::view::explore::GALLERY_OPTIONS_ID;
        measure_control(marker.into()).then(move |option| {
            let reveal = move || reveal_control(id.into(), generation, AnnotationReveal::Control);
            if option.is_some_and(|bounds| bounds.target.height > 0.0) {
                return reveal();
            }
            scroll_control_into_view(toggle.into(), AnnotationReveal::Control).chain(
                measure_control(toggle.into()).then(move |button| {
                    if button
                        .and_then(|bounds| bounds.visible())
                        .is_some_and(|visible| {
                            click(crate::presentation_surface::physical_bounds(visible, scale))
                        })
                    {
                        after_presentation(()).then(move |()| reveal())
                    } else {
                        locate(id.into(), generation)
                    }
                }),
            )
        })
    }

    pub(super) fn arm(&mut self, driver: &Driver, control: impl Into<String>) -> Task<RootMessage> {
        if !self.begin_location() {
            return Task::none();
        }
        locate(control.into(), driver.generation)
    }

    pub(super) fn arm_scrolled(
        &mut self,
        driver: &Driver,
        control: impl Into<String>,
        offset: RelativeOffset,
    ) -> Task<RootMessage> {
        if !self.begin_location() {
            return Task::none();
        }
        let control = control.into();
        iced::widget::operation::snap_to(crate::view::PAGE_SCROLL_ID, offset)
            .chain(scroll_control_into_view(
                control.clone(),
                AnnotationReveal::Control,
            ))
            .chain(locate(control, driver.generation))
    }
}

impl RevealState {
    pub(super) fn location_completed(&mut self) {
        self.location_pending = false;
    }
    pub(super) fn location_pending(&self) -> bool {
        self.location_pending
    }
    pub(super) fn begin_location(&mut self) -> bool {
        if self.location_pending {
            return false;
        }
        self.location_pending = true;
        true
    }
    pub(super) fn replace_numeric_value(&mut self, replacement: String) {
        self.numeric_replacement = replacement;
    }
    pub(super) fn replace_numeric_input(&self, bounds: Rectangle, selection: usize) -> bool {
        replace_number_input(bounds, &self.numeric_replacement, selection)
    }
}

#[cfg(test)]
pub(in crate::integration_control) mod tests;
