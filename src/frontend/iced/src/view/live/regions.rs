use super::{
    Message,
    classes::{Edit, Mutation},
    crop_editor,
};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::presentation_surface::{SurfaceGesture, SurfaceGestureKind, geometry::Handle};
use crate::view::shared::{image_assist::choice, status_text};
use crate::view::workflow::fields;
use iced::widget::{column, container, keyed_column, row, text};

pub(super) fn next_id(ids: impl Iterator<Item = u32>) -> Option<u32> {
    ids.max().unwrap_or(0).checked_add(1)
}

#[derive(Debug, Clone)]
pub enum Action {
    Crop(u16, LiveCropRule),
    Select(u32),
    New(LiveRuleKind),
    Target(Option<LiveClassKey>),
    Kind(LiveRuleKind),
    Toggle,
    AllowCutoff(bool),
    Delete,
}
struct Stroke {
    binding: LiveSpatialBinding,
    start: (u32, u32),
    handle: Option<crop_editor::Drag>,
    previewed_region: Option<u32>,
}
#[derive(Default)]
pub(super) struct Editor {
    selected: Option<u32>,
    new: Option<LiveRuleKind>,
    target: Option<LiveClassKey>,
    stroke: Option<Stroke>,
}

fn change(
    operation: LiveListOperation,
    index: usize,
    value: Option<LivePolicyRegion>,
    delivery: LiveEditDelivery,
) -> Edit {
    Edit::Mutation(
        Mutation::LiveRegionEdit(LiveRegionEdit {
            operation,
            index: index as u16,
            destination: 0,
            value,
        }),
        delivery,
    )
}
impl Editor {
    pub(super) fn stroke_binding(&self) -> Option<&LiveSpatialBinding> {
        self.stroke.as_ref().map(|stroke| &stroke.binding)
    }
    pub(super) fn cancel_stroke(&mut self) -> Option<Edit> {
        self.stroke.take()?.previewed_region.map(Edit::AbortRegion)
    }
    pub(super) fn active(&self) -> bool {
        self.selected.is_some() || self.new.is_some()
    }
    pub(super) fn selected<'a>(
        &self,
        policy: &'a LiveDetectionPolicy,
    ) -> Option<(usize, &'a LivePolicyRegion)> {
        policy
            .regions
            .iter()
            .enumerate()
            .find(|(_, r)| Some(r.id.value) == self.selected)
    }
    pub(super) fn update(&mut self, policy: &LiveDetectionPolicy, action: Action) -> Option<Edit> {
        match action {
            Action::Crop(index, value) => Some(Edit::Mutation(
                Mutation::LiveCropRuleEdit(LiveCropRuleEdit { index, value }),
                LiveEditDelivery::Commit,
            )),
            Action::Select(id) => {
                self.selected = Some(id);
                self.new = None;
                None
            }
            Action::New(kind) => {
                self.new = Some(kind);
                self.selected = None;
                None
            }
            Action::Target(target) if self.selected.is_none() => {
                self.target = target;
                None
            }
            _ => {
                let (index, r) = self.selected(policy)?;
                let mut region = r.clone();
                match action {
                    Action::Target(t) => region.target = t,
                    Action::Kind(k) => region.kind = k,
                    Action::Toggle => region.enabled = !region.enabled,
                    Action::AllowCutoff(value) => region.allowcutoff = value,
                    Action::Delete => {
                        self.selected = None;
                        return Some(change(
                            LiveListOperation::Remove,
                            index,
                            None,
                            LiveEditDelivery::Commit,
                        ));
                    }
                    _ => return None,
                }
                (region.kind == LiveRuleKind::Background || region.target.is_some()).then(|| {
                    change(
                        LiveListOperation::Replace,
                        index,
                        Some(region),
                        LiveEditDelivery::Commit,
                    )
                })
            }
        }
    }
    pub(super) fn view<'a>(
        &self,
        policy: &'a LiveDetectionPolicy,
        rows: &'a [LiveCatalogPage],
        editable: bool,
        mapping: Option<&LiveSpatialBinding>,
        crops: &'a [VisualRegion],
    ) -> Element<'a, Message> {
        let button = |key: String, label: String, selected: bool, action: Option<Action>| {
            choice(
                format!("live.region.{key}"),
                label,
                selected,
                action
                    .filter(|a| editable || matches!(a, Action::Select(_)))
                    .map(Message::Region),
            )
        };
        // Choosing a tool needs no pixel read. The press on the image admits its
        // exact drawn mapping before creating or changing any region.
        let add =
            policy.regions.len() < constraint_livedetectionpolicyregions().maximum_items as usize;
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled() {
            crate::presentation_surface::emit_surface_trace(&format!(
                "{{\"event\":\"iced.live.region_controls\",\"editable\":{},\"mapping\":{},\"add\":{},\"active\":{}}}",
                editable,
                mapping.is_some(),
                add,
                self.active(),
            ));
        }
        let mut fields = column![
            row![
                button(
                    "new.allowed".into(),
                    "Draw class rectangle".into(),
                    self.new == Some(LiveRuleKind::Allowed),
                    add.then_some(Action::New(LiveRuleKind::Allowed))
                ),
                button(
                    "new.background".into(),
                    "Draw background".into(),
                    self.new == Some(LiveRuleKind::Background),
                    add.then_some(Action::New(LiveRuleKind::Background))
                )
            ]
            .spacing(4)
            .wrap()
        ]
        .spacing(5);
        if !crops.is_empty() {
            let left = crops.iter().map(|r| r.x).min();
            let right = crops.iter().map(|r| r.x).max();
            fields = fields.push(
                keyed_column(crops.iter().enumerate().map(|(index, crop)| {
                    let rule = policy.crops.get(index).cloned().unwrap_or_else(|| {
                        default_livecroprule().expect("generated crop defaults")
                    });
                    let title = if crops.len() == 3 && left != right {
                        if Some(crop.x) == left {
                            "Left crop".to_owned()
                        } else if Some(crop.x) == right {
                            "Right crop".to_owned()
                        } else {
                            "Center crop".to_owned()
                        }
                    } else {
                        format!("Crop {}", index + 1)
                    };
                    let background = rule.clone();
                    let saving = rule.clone();
                    (
                        index,
                        column![
                            text(title),
                            row![
                                container(fields::toggle(
                                    "Background",
                                    rule.background,
                                    editable,
                                    move |v| {
                                        Message::Region(Action::Crop(
                                            index as u16,
                                            LiveCropRule {
                                                background: v,
                                                ..background.clone()
                                            },
                                        ))
                                    }
                                ))
                                .id(format!("live.crop.{index}.background"))
                                .width(iced::Fill),
                                container(fields::toggle(
                                    "Include in saves",
                                    rule.savefalsepositives,
                                    editable && rule.background,
                                    move |v| {
                                        Message::Region(Action::Crop(
                                            index as u16,
                                            LiveCropRule {
                                                savefalsepositives: v,
                                                ..saving.clone()
                                            },
                                        ))
                                    }
                                ))
                                .id(format!("live.crop.{index}.save"))
                                .width(iced::Fill)
                            ]
                            .spacing(12)
                            .wrap(),
                        ]
                        .spacing(5)
                        .into(),
                    )
                }))
                .spacing(10),
            );
        }
        fields = fields.push(keyed_column(policy.regions.iter().map(|r| {
            (
                r.id.value,
                button(
                    r.id.value.to_string(),
                    format!(
                        "{:?} {} · {} · ({}, {}) {} × {}{}",
                        r.kind,
                        r.id.value,
                        r.target.as_ref().map_or("All classes", |k| &k.name.value),
                        r.area.x,
                        r.area.y,
                        r.area.width,
                        r.area.height,
                        if r.enabled { "" } else { " · disabled" }
                    ),
                    self.selected == Some(r.id.value),
                    Some(Action::Select(r.id.value)),
                ),
            )
        })));
        let selected = self.selected(policy).map(|(_, r)| r);
        if let Some(r) = selected {
            fields = fields
                .push(
                    container(fields::toggle(
                        "Allow cutoff",
                        r.allowcutoff,
                        editable,
                        |value| Message::Region(Action::AllowCutoff(value)),
                    ))
                    .id("live.region.allow-cutoff"),
                )
                .push(status_text(if r.allowcutoff {
                    if r.kind == LiveRuleKind::Allowed {
                        "Clip crossing boxes and masks to this region."
                    } else {
                        "Crossing detections qualify as background."
                    }
                } else {
                    "The entire object box must fit inside this region."
                }));
            fields = fields.push(
                row![
                    button(
                        "enabled".into(),
                        if r.enabled { "Disable" } else { "Enable" }.into(),
                        false,
                        Some(Action::Toggle)
                    ),
                    button(
                        "delete".into(),
                        "Delete".into(),
                        false,
                        Some(Action::Delete)
                    ),
                    button(
                        "kind".into(),
                        if r.kind == LiveRuleKind::Allowed {
                            "Make background"
                        } else {
                            "Make class allowed"
                        }
                        .into(),
                        false,
                        if r.kind == LiveRuleKind::Allowed {
                            Some(Action::Kind(LiveRuleKind::Background))
                        } else {
                            r.target
                                .as_ref()
                                .map(|_| Action::Kind(LiveRuleKind::Allowed))
                        }
                    )
                ]
                .spacing(4)
                .wrap(),
            );
            if mapping != Some(&r.binding) {
                fields = fields.push(status_text(
                    "This rectangle belongs to a different source crop",
                ));
            }
        }
        if self.active() {
            let target = selected.map_or(self.target.as_ref(), |r| r.target.as_ref());
            let kind = selected.map(|r| r.kind).or(self.new);
            let mut choices = row![].spacing(4);
            if kind == Some(LiveRuleKind::Background) {
                choices = choices.push(button(
                    "all".into(),
                    "All classes".into(),
                    target.is_none(),
                    Some(Action::Target(None)),
                ));
            }
            for key in rows.iter().filter_map(|r| r.key.as_ref()) {
                choices = choices.push(button(
                    format!("class.{}.{}", key.catalog, key.name.value),
                    key.name.value.clone(),
                    target == Some(key),
                    Some(Action::Target(Some(key.clone()))),
                ));
            }
            fields = fields
                .push(text("Class assignment"))
                .push(choices.wrap())
                .push(status_text(
                    if self.new == Some(LiveRuleKind::Allowed) && target.is_none() {
                        "Choose a class, then drag its rectangle on the image"
                    } else if self.new.is_some() {
                        "Drag on the image to draw the rectangle"
                    } else {
                        "Drag the rectangle to move it, or drag an edge or corner to resize"
                    },
                ));
        }
        fields.into()
    }
    pub(super) fn gesture(
        &mut self,
        policy: &LiveDetectionPolicy,
        b: &LiveSpatialBinding,
        begin: bool,
        g: SurfaceGesture,
    ) -> Option<Edit> {
        if g.kind == SurfaceGestureKind::Cancel {
            return self.cancel_stroke();
        }
        if g.kind == SurfaceGestureKind::Viewport {
            return None;
        }
        let (x, y) = (
            g.sample
                .content_x
                .floor()
                .clamp(0.0, (b.sampled.width - 1) as f32) as u32,
            g.sample
                .content_y
                .floor()
                .clamp(0.0, (b.sampled.height - 1) as f32) as u32,
        );
        if self.stroke_binding().is_some_and(|original| original != b) {
            return self.cancel_stroke();
        }
        if self.stroke.is_none() {
            if !begin || g.kind != SurfaceGestureKind::Pointer || !g.sample.pressed {
                return None;
            }
            if let Some(kind) = self.new {
                if kind == LiveRuleKind::Allowed && self.target.is_none() {
                    return None;
                }
                self.stroke = Some(Stroke {
                    binding: b.clone(),
                    start: (x, y),
                    handle: None,
                    previewed_region: None,
                });
            } else {
                let hit = |r: &LivePolicyRegion| {
                    if r.binding != *b {
                        return None;
                    }
                    let area = iced::Rectangle {
                        x: (r.area.x - b.sampled.x) as f32,
                        y: (r.area.y - b.sampled.y) as f32,
                        width: r.area.width as f32,
                        height: r.area.height as f32,
                    };
                    Handle::hit(area, iced::Point::new(x as f32, y as f32))
                };
                let (r, h) = self
                    .selected(policy)
                    .and_then(|(_, r)| Some((r, hit(r)?)))
                    .or_else(|| policy.regions.iter().rev().find_map(|r| Some((r, hit(r)?))))?;
                self.selected = Some(r.id.value);
                let area = VisualRegion {
                    x: r.area.x - b.sampled.x,
                    y: r.area.y - b.sampled.y,
                    width: r.area.width,
                    height: r.area.height,
                };
                self.stroke = Some(Stroke {
                    binding: b.clone(),
                    start: (x, y),
                    handle: Some(crop_editor::Drag::new(
                        b.geometry.clone(),
                        h,
                        (x as f32, y as f32),
                        area,
                    )),
                    previewed_region: None,
                });
                return None;
            }
        }
        let stroke = self.stroke.as_ref()?;
        let local = if let Some(drag) = &stroke.handle {
            let e = VisualExtent {
                width: b.sampled.width,
                height: b.sampled.height,
            };
            drag.bounded_region((x as f32, y as f32), &e, &e)
        } else {
            VisualRegion {
                x: stroke.start.0.min(x),
                y: stroke.start.1.min(y),
                width: stroke.start.0.abs_diff(x) + 1,
                height: stroke.start.1.abs_diff(y) + 1,
            }
        };
        let area = VisualRegion {
            x: local.x + b.sampled.x,
            y: local.y + b.sampled.y,
            ..local
        };
        let previewed = stroke.previewed_region.is_some();
        let (index, mut region, operation) = if stroke.handle.is_none() && !previewed {
            let mut r = default_livepolicyregion().ok()?;
            r.id.value = next_id(policy.regions.iter().map(|r| r.id.value))?;
            r.kind = self.new?;
            r.target = self.target.clone();
            r.binding = b.clone();
            (policy.regions.len(), r, LiveListOperation::Insert)
        } else {
            let (i, r) = self.selected(policy)?;
            (i, r.clone(), LiveListOperation::Replace)
        };
        self.selected = Some(region.id.value);
        let end = g.kind == SurfaceGestureKind::End || !g.sample.pressed;
        if end {
            self.stroke = None;
            self.new = None;
        }
        if operation == LiveListOperation::Replace && region.area == area {
            return (end && previewed).then_some(Edit::Apply);
        }
        region.area = area;
        if let Some(stroke) = &mut self.stroke
            && stroke.previewed_region.replace(region.id.value).is_none()
        {
            return Some(Edit::FirstRegionPreview(LiveRegionEdit {
                operation,
                index: index as u16,
                destination: 0,
                value: Some(region),
            }));
        }
        Some(change(
            operation,
            index,
            Some(region),
            if end {
                LiveEditDelivery::Commit
            } else {
                LiveEditDelivery::Preview
            },
        ))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::presentation_surface::SurfaceSample;
    #[test]
    fn one_stroke_previews_and_releases_in_the_bound_source_crop() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut policy = model
            .settings_snapshot
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy;
        let geometry = LiveSpatialBinding {
            source: LiveSource::Screen,
            geometry: LiveGeometryIdentity {
                session: 4,
                generation: 7,
            },
            sourceextent: VisualExtent {
                width: 900,
                height: 700,
            },
            sampled: VisualRegion {
                x: 40,
                y: 50,
                width: 640,
                height: 480,
            },
        };
        let point = |x, y, pressed| SurfaceGesture {
            kind: SurfaceGestureKind::Pointer,
            sample: SurfaceSample {
                width: 800,
                height: 600,
                x: 0,
                y: 0,
                content_x: x,
                content_y: y,
                pressed,
            },
        };
        let mut editor = Editor::default();
        editor.update(&policy, Action::New(LiveRuleKind::Background));
        let Some(Edit::FirstRegionPreview(first)) =
            editor.gesture(&policy, &geometry, true, point(8.5, 9.5, true))
        else {
            panic!("missing insertion")
        };
        let first = first.value.unwrap();
        assert_eq!(first.binding, geometry);
        assert_eq!((first.area.x, first.area.y), (48, 59));
        policy.regions.push(first);
        let Some(Edit::Mutation(Mutation::LiveRegionEdit(end), LiveEditDelivery::Commit)) =
            editor.gesture(&policy, &geometry, false, point(19.5, 29.5, false))
        else {
            panic!("missing release")
        };
        let area = end.value.unwrap().area;
        assert_eq!(
            area,
            VisualRegion {
                x: 48,
                y: 59,
                width: 12,
                height: 21
            }
        );
        assert!(
            editor
                .gesture(&policy, &geometry, false, point(19.5, 29.5, false))
                .is_none()
        );
    }
}
