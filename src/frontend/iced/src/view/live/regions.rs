use super::{
    Message,
    classes::{Edit, Mutation},
    crop_editor,
};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::presentation_surface::{SurfaceGesture, SurfaceGestureKind, geometry::Handle};
use crate::view::shared::{
    controls::{choice, grid, summary_detail},
    status_text,
};
use crate::view::workflow::fields;
use iced::widget::{column, container, text};

pub(super) fn next_id(ids: impl Iterator<Item = u32>) -> Option<u32> {
    ids.max().unwrap_or(0).checked_add(1)
}

#[derive(Debug, Clone)]
pub enum Action {
    Crop(u16, LiveCropRule),
    Select(u32),
    Close,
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
    collapsed_region: Option<u32>,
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
            Action::Close => {
                self.collapsed_region = self.selected.take();
                self.new = None;
                None
            }
            Action::Select(id) => {
                self.collapsed_region = None;
                self.selected = Some(id);
                self.new = None;
                None
            }
            Action::New(kind) => {
                self.collapsed_region = None;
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
                    .filter(|a| editable || matches!(a, Action::Select(_) | Action::Close))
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
        let mut fields = column![grid(166.0, 2).extend([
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
        ])]
        .spacing(5);
        if !crops.is_empty() {
            let left = crops.iter().map(|r| r.x).min();
            let right = crops.iter().map(|r| r.x).max();
            fields = fields.push(grid(210.0, 3).extend(crops.iter().enumerate().map(
                |(index, crop)| {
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
                    column![
                        text(title),
                        column![
                            container(crate::view::shared::controls::toggle_cell(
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
                            container(crate::view::shared::controls::toggle_cell(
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
                        .spacing(2),
                    ]
                    .spacing(5)
                    .into()
                },
            )));
        }
        let summaries = grid(220.0, 3).extend(policy.regions.iter().map(|r| {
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
                Some(if self.selected == Some(r.id.value) {
                    Action::Close
                } else {
                    Action::Select(r.id.value)
                }),
            )
        }));
        let mut detail = column![].spacing(6);
        let retained = self.selected.or(self.collapsed_region);
        let displayed = policy
            .regions
            .iter()
            .enumerate()
            .find(|(_, r)| Some(r.id.value) == retained);
        let selected = displayed.map(|(_, region)| region);
        if let Some(r) = selected {
            detail = detail
                .push(
                    container(fields::toggle(
                        "Allow cutoff",
                        r.allowcutoff,
                        editable,
                        |value| Message::Region(Action::AllowCutoff(value)),
                    ))
                    .id("live.region.allow-cutoff"),
                )
                .push(text(if r.allowcutoff {
                    if r.kind == LiveRuleKind::Allowed {
                        "Clip crossing boxes and masks to this region."
                    } else {
                        "Crossing detections qualify as background."
                    }
                } else {
                    "The entire object box must fit inside this region."
                }));
            detail = detail.push(
                grid(140.0, 3).extend([
                    button(
                        "enabled".into(),
                        if r.enabled { "Disable" } else { "Enable" }.into(),
                        false,
                        Some(Action::Toggle),
                    ),
                    button(
                        "delete".into(),
                        "Delete".into(),
                        false,
                        Some(Action::Delete),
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
                        },
                    ),
                ]),
            );
            if mapping != Some(&r.binding) {
                detail = detail.push(status_text(
                    "This rectangle belongs to a different source crop",
                ));
            }
        }
        if self.new.is_some() || selected.is_some() {
            let target = selected.map_or(self.target.as_ref(), |r| r.target.as_ref());
            let kind = selected.map(|r| r.kind).or(self.new);
            let mut choices = grid(130.0, 4);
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
            detail = detail
                .push(text("Class assignment"))
                .push(choices)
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
        if let Some((index, region)) = displayed {
            fields = fields.push(summary_detail(
                summaries,
                self.selected.is_some(),
                Some((
                    index,
                    format!("live.region.{}.editor", region.id.value),
                    detail.into(),
                )),
            ));
        } else {
            fields = fields.push(summary_detail(summaries, false, None));
            if self.new.is_some() {
                fields = fields.push(detail);
            }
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
                let point = iced::Point::new(x as f32, y as f32);
                let hit = |region: &LivePolicyRegion| {
                    if region.binding != *b {
                        return None;
                    }
                    let rect = iced::Rectangle {
                        x: (region.area.x - b.sampled.x) as f32,
                        y: (region.area.y - b.sampled.y) as f32,
                        width: region.area.width as f32,
                        height: region.area.height as f32,
                    };
                    Handle::hit(rect, point).map(|handle| (rect, handle))
                };
                let mut picked = self
                    .selected(policy)
                    .and_then(|(_, region)| Some((region, hit(region)?)));
                // A visible selected handle owns its resize. Within a selected
                // body the outlines beneath the cursor are still reachable:
                // prefer a strictly enclosed region, preserving paint order
                // for unrelated overlaps and selection for coincident shapes.
                if !picked.is_some_and(|(_, (rect, handle))| {
                    handle != crate::presentation_surface::geometry::MOVE
                        && handle.bounds(rect).contains(point)
                }) {
                    for region in policy.regions.iter().rev() {
                        let Some((rect, handle)) = hit(region) else {
                            continue;
                        };
                        if picked.is_none_or(|(_, (outer, _))| {
                            outer != rect && outer.intersection(&rect) == Some(rect)
                        }) {
                            picked = Some((region, (rect, handle)));
                        }
                    }
                }
                let (r, (_, h)) = picked?;
                self.selected = Some(r.id.value);
                self.collapsed_region = None;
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
        // Touching outlines still reserve the selected region's own handle.
        let mut outer = policy.regions[0].clone();
        outer.area = VisualRegion {
            x: 80,
            y: 90,
            width: 160,
            height: 120,
        };
        let mut inner = outer.clone();
        inner.id.value += 1;
        inner.area = VisualRegion {
            x: 180,
            y: 130,
            width: 60,
            height: 40,
        };
        policy.regions = vec![outer.clone(), inner];
        editor.update(&policy, Action::Select(outer.id.value));
        assert!(
            editor
                .gesture(&policy, &geometry, true, point(200.0, 100.0, true))
                .is_none()
        );
        let Some(Edit::FirstRegionPreview(resize)) =
            editor.gesture(&policy, &geometry, false, point(216.0, 100.0, true))
        else {
            panic!("selected right handle")
        };
        let resized = resize.value.unwrap();
        assert_eq!(resized.id, outer.id);
        assert_eq!(resized.area.x, outer.area.x);
        assert_eq!(resized.area.width, outer.area.width + 16);

        outer.area.x = geometry.sampled.x;
        outer.area.y = geometry.sampled.y;
        let inner = &mut policy.regions[1];
        inner.area = VisualRegion {
            x: geometry.sampled.x + 30,
            y: geometry.sampled.y + 1,
            width: 24,
            height: 3,
        };
        let inner_id = inner.id.clone();
        policy.regions[0] = outer.clone();
        for (start_x, id, expected) in [
            (
                42.0,
                inner_id,
                VisualRegion {
                    x: geometry.sampled.x + 30,
                    y: geometry.sampled.y + 21,
                    width: 24,
                    height: 3,
                },
            ),
            (
                68.0,
                outer.id.clone(),
                VisualRegion {
                    x: geometry.sampled.x,
                    y: geometry.sampled.y + 20,
                    width: 160,
                    height: 100,
                },
            ),
        ] {
            let mut editor = Editor::default();
            editor.update(&policy, Action::Select(outer.id.value));
            assert!(
                editor
                    .gesture(&policy, &geometry, true, point(start_x, 3.0, true))
                    .is_none()
            );
            let Some(Edit::FirstRegionPreview(preview)) =
                editor.gesture(&policy, &geometry, false, point(start_x, 23.0, true))
            else {
                panic!("region drag between painted handles")
            };
            let region = preview.value.unwrap();
            assert_eq!(region.id, id);
            assert_eq!(region.area, expected);
        }
    }
}
