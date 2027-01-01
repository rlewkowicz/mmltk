use super::{
    Message,
    classes::{Edit, Mutation},
    crop_editor,
};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::presentation_surface::{SurfaceGesture, SurfaceGestureKind, geometry::Handle};

/// Choose one above the largest region ID, starting at one and failing on overflow.
pub(super) fn next_id(ids: impl Iterator<Item = u32>) -> Option<u32> {
    ids.max().unwrap_or(0).checked_add(1)
}

/// Describes a policy edit or a local change to the drawing tool.
#[derive(Debug, Clone)]
pub enum Action {
    /// Commit a rule for one crop position.
    Crop(
        /// Zero-based crop position in the displayed sequence.
        u16,
        /// Complete replacement including background and false-positive collection choices.
        LiveCropRule,
    ),
    /// Open an existing region for editing and disarm creation.
    Select(
        /// Stable policy region ID to select.
        u32,
    ),
    /// Collapse details while retaining the previous region for display.
    Close,
    /// Arm a drawing tool and leave the existing selection.
    New(
        /// Policy kind to apply to the next drawn rectangle.
        LiveRuleKind,
    ),
    /// Assign a class to the selected region or prepare one for creation.
    Target(
        /// Class key to assign, with absence denoting unrestricted targeting where permitted.
        Option<LiveClassKey>,
    ),
    /// Replace the selected region's policy category.
    Kind(
        /// Proposed category, requiring a target for an allowed region.
        LiveRuleKind,
    ),
    /// Invert the selected region's enabled state.
    Toggle,
    /// Set whether the selected rule permits cutoff.
    AllowCutoff(
        /// Requested cutoff permission for this region.
        bool,
    ),
    /// Remove the selected rule and clear selection.
    Delete,
}
/// Presents available catalog targets and the current assignment.
pub(crate) struct LiveTargets<'a> {
    /// Whether the policy permits changing the assigned class.
    pub(crate) editable: bool,
    /// Whether the background rule permits an unrestricted target.
    pub(crate) allow_all: bool,
    /// Whether the user can clear the current class restriction.
    pub(crate) clear: bool,
    /// Borrowed key on the displayed rule or pending drawing tool.
    pub(crate) assigned: Option<&'a LiveClassKey>,
    /// Catalog pages supplying selectable class keys.
    pub(crate) rows: &'a [LiveCatalogPage],
}

impl crate::studio::Page for LiveTargets<'_> {
    /// Use Live context for the class target picker.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Describes a selectable catalog class and its selection state.
pub(crate) struct Target<'a> {
    /// Borrowed catalog identity passed back when chosen.
    pub(crate) key: &'a LiveClassKey,
    /// Whether this class matches the assigned target.
    pub(crate) active: bool,
}

impl LiveTargets<'_> {
    /// Yield keyed catalog rows in order, marking the current assignment.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Target<'_>> {
        self.rows
            .iter()
            .filter_map(|row| row.key.as_ref())
            .map(|key| Target {
                key,
                active: self.assigned == Some(key),
            })
    }
}

/// Pairs displayed crop geometry with positionally corresponding policy rules.
pub(crate) struct CropRules<'a> {
    /// Sample rectangles used to infer horizontal orientation.
    crops: &'a [VisualRegion],
    /// Configured crop policies, which may omit trailing defaults.
    rules: &'a [LiveCropRule],
}

/// Provides one crop policy and its position in the preview.
pub(crate) struct CropRule {
    /// Zero-based index used when committing a crop change.
    pub(crate) index: u16,
    /// Three preview crops span at least two different horizontal origins.
    pub(crate) oriented: bool,
    /// Whether this crop starts at the minimum horizontal coordinate.
    pub(crate) left: bool,
    /// Whether this crop starts at the maximum horizontal coordinate.
    pub(crate) right: bool,
    /// Configured rule or generated default for this position.
    pub(crate) rule: LiveCropRule,
}

impl CropRules<'_> {
    /// Report whether the preview has no crop rectangles.
    pub(crate) fn is_empty(&self) -> bool {
        self.crops.is_empty()
    }

    /// Yield a rule per crop, filling absent entries with generated defaults.
    pub(crate) fn iter(&self) -> impl Iterator<Item = CropRule> {
        let left = self.crops.iter().map(|r| r.x).min();
        let right = self.crops.iter().map(|r| r.x).max();
        self.crops
            .iter()
            .enumerate()
            .map(move |(index, crop)| CropRule {
                index: index as u16,
                oriented: self.crops.len() == 3 && left != right,
                left: Some(crop.x) == left,
                right: Some(crop.x) == right,
                rule: self
                    .rules
                    .get(index)
                    .cloned()
                    .unwrap_or_else(|| default_livecroprule().expect("generated crop defaults")),
            })
    }
}

/// Combines crop choices, drawing tools and the region detail panel.
pub(crate) struct LiveRegions<'a> {
    /// Crop rectangles paired with editable collection policies.
    pub(crate) crops: CropRules<'a>,
    /// Class choices for the displayed region or pending tool.
    pub(crate) targets: LiveTargets<'a>,
    /// Selected or recently collapsed rule if still present.
    pub(crate) detail: Option<&'a LivePolicyRegion>,
    /// Zero-based detail position, defaulting to zero when absent.
    pub(crate) detail_index: usize,
    /// Whether policy mutations are currently available.
    pub(crate) editable: bool,
    /// Whether editing is allowed and the region count is below the schema limit.
    pub(crate) can_add: bool,
    /// Whether an existing region is selected for expanded editing.
    pub(crate) open: bool,
    /// Whether the next stroke draws an allowed region.
    pub(crate) allowed: bool,
    /// Whether the next stroke draws a background region.
    pub(crate) background: bool,
    /// Whether the displayed region lacks a matching current spatial binding.
    pub(crate) foreign: bool,
    /// Borrowed rules in policy order for the summary list.
    regions: &'a [LivePolicyRegion],
    /// Open region ID used for highlighting.
    selected: Option<u32>,
}

impl crate::studio::Page for LiveRegions<'_> {
    /// Bind the region panel to Live feature actions.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Describes one policy row without copying its geometry.
pub(crate) struct Summary<'a> {
    /// Policy entry borrowed for the life of the summary.
    pub(crate) region: &'a LivePolicyRegion,
    /// Whether this row owns the open editor.
    pub(crate) selected: bool,
    /// Optional assigned class name borrowed from the region key.
    pub(crate) target: Option<&'a str>,
}

impl LiveRegions<'_> {
    /// Enumerate policy summaries in order with selection and target names.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Summary<'_>> {
        self.regions.iter().map(|region| Summary {
            region,
            selected: self.selected == Some(region.id.value),
            target: region.target.as_ref().map(|key| key.name.value.as_str()),
        })
    }
}

/// Retains geometry and preview identity between pointer events.
struct Stroke {
    /// Spatial mapping captured on press and required for subsequent updates.
    binding: LiveSpatialBinding,
    /// Initial pixel in sample-local coordinates, clamped to the image.
    start: (u32, u32),
    /// Move or resize operation, absent when drawing a new rectangle.
    handle: Option<crop_editor::Drag>,
    /// First previewed region ID used to roll back a cancelled stroke.
    previewed_region: Option<u32>,
}
/// Tracks selection, drawing intent and any in-progress pointer operation.
#[derive(Default)]
pub(super) struct Editor {
    /// Stable ID of the open policy region.
    selected: Option<u32>,
    /// Last closed ID whose detail can remain visible.
    collapsed_region: Option<u32>,
    /// Armed rule kind awaiting completion of a drawing stroke.
    new: Option<LiveRuleKind>,
    /// Class choice staged for the next region.
    target: Option<LiveClassKey>,
    /// Pointer edit bound to the image on which the press began.
    stroke: Option<Stroke>,
}

/// Wrap an indexed policy mutation with its preview or commit delivery.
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
    /// Borrow the mapping captured by the active pointer stroke.
    pub(super) fn stroke_binding(&self) -> Option<&LiveSpatialBinding> {
        self.stroke.as_ref().map(|stroke| &stroke.binding)
    }
    /// Discard the stroke and request rollback only if a preview was issued.
    pub(super) fn cancel_stroke(&mut self) -> Option<Edit> {
        self.stroke.take()?.previewed_region.map(Edit::AbortRegion)
    }
    /// Report whether a region is selected or a creation tool is armed.
    #[cfg(target_arch = "wasm32")]
    pub(super) fn active(&self) -> bool {
        self.selected.is_some() || self.new.is_some()
    }
    /// Resolve the stored ID to its current policy index and borrowed region.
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
    /// Apply local tool choices or emit a valid committed policy change.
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
    /// Present drawing tools independently of image availability and flag mismatched region
    /// bindings.
    pub(super) fn view<'a>(
        &self,
        policy: &'a LiveDetectionPolicy,
        rows: &'a [LiveCatalogPage],
        editable: bool,
        mapping: Option<&LiveSpatialBinding>,
        crops: &'a [VisualRegion],
    ) -> Element<'a, Message> {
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
        use crate::studio::live_regions::{self, Action as Input};
        let retained = self.selected.or(self.collapsed_region);
        let displayed = policy
            .regions
            .iter()
            .enumerate()
            .find(|(_, r)| Some(r.id.value) == retained);
        let detail = displayed.map(|(_, region)| region);
        let allow_all = detail.map(|r| r.kind).or(self.new) == Some(LiveRuleKind::Background);
        let targets = LiveTargets {
            editable,
            allow_all,
            clear: editable && allow_all,
            assigned: detail.map_or(self.target.as_ref(), |r| r.target.as_ref()),
            rows,
        };
        let regions = LiveRegions {
            crops: CropRules {
                crops,
                rules: &policy.crops,
            },
            targets,
            detail,
            detail_index: displayed.map_or(0, |(index, _)| index),
            editable,
            can_add: add && editable,
            open: self.selected.is_some(),
            allowed: self.new == Some(LiveRuleKind::Allowed),
            background: self.new == Some(LiveRuleKind::Background),
            foreign: detail.is_some_and(|region| mapping != Some(&region.binding)),
            regions: &policy.regions,
            selected: self.selected,
        };
        live_regions::view(&live_regions::State::default(), &regions).map(|input| {
            Message::Region(match input {
                Input::RegionsEdit(edit) => edit,
                Input::RegionsBackground(index, rule, background) => {
                    Action::Crop(index, LiveCropRule { background, ..rule })
                }
                Input::RegionsSave(index, rule, savefalsepositives) => Action::Crop(
                    index,
                    LiveCropRule {
                        savefalsepositives,
                        ..rule
                    },
                ),
                Input::RegionsTargetsClear => Action::Target(None),
                Input::RegionsTargetsChoose(key) => Action::Target(Some(key)),
            })
        })
    }

    /// Track bounded pixel edits on the pressed mapping, prioritizing selected resize handles and
    /// nested regions and aborting previews when mappings change.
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
                    let origin = crate::presentation_surface::geometry::sampled_origin(
                        &region.area,
                        &b.sampled,
                        |v| v,
                    );
                    let rect = iced::Rectangle {
                        x: origin.0 as f32,
                        y: origin.1 as f32,
                        width: region.area.width as f32,
                        height: region.area.height as f32,
                    };
                    Handle::hit(rect, point).map(|handle| (rect, handle, origin))
                };
                let mut picked = self
                    .selected(policy)
                    .and_then(|(_, region)| Some((region, hit(region)?)));
                // A visible selected handle owns its resize. Within a selected
                // body the outlines beneath the cursor are still reachable:
                // prefer a strictly enclosed region, preserving paint order
                // for unrelated overlaps and selection for coincident shapes.
                if !picked.is_some_and(|(_, (rect, handle, _))| {
                    handle != crate::presentation_surface::geometry::MOVE
                        && handle.bounds(rect).contains(point)
                }) {
                    for region in policy.regions.iter().rev() {
                        let Some((rect, handle, origin)) = hit(region) else {
                            continue;
                        };
                        if picked.is_none_or(|(_, (outer, _, _))| {
                            outer != rect && outer.intersection(&rect) == Some(rect)
                        }) {
                            picked = Some((region, (rect, handle, origin)));
                        }
                    }
                }
                let (r, (_, h, origin)) = picked?;
                self.selected = Some(r.id.value);
                self.collapsed_region = None;
                let area = VisualRegion {
                    x: origin.0,
                    y: origin.1,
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
