use crate::generated::{
    AnnotationColorChannel, AnnotationColorRange, AnnotationColorRangeMember, AnnotationEdit,
    AnnotationEditRequest, AnnotationHandleRole, AnnotationMaskColorsEdit, AnnotationObject,
    AnnotationPoint, AnnotationPointerTarget, AnnotationShape, AnnotationSplineHandleEdit,
    AnnotationSplineHandleMode,
};

/// Input from the annotation inspector, toolbar or object list.
#[derive(Debug, Clone)]
pub enum Message {
    /// Notify the parent that an inspector field owns keyboard input.
    TextFocused,
    /// Switch the document’s active drawing tool.
    ToolSelected(
        /// Generated tool chosen by pointer or keyboard.
        crate::generated::AnnotationTool,
    ),
    /// Invoke an available action on the current selection.
    Sidebar(
        /// Document command selected in the properties panel.
        crate::generated::AnnotationSidebarCommand,
    ),
    /// Change the editor’s hold-on-save behavior.
    HoldChanged(
        /// Requested hold state after the toggle.
        bool,
    ),
    /// Update the brush setting independently of document edits.
    BrushRadiusChanged(
        /// Proposed brush radius in image pixels.
        i32,
    ),
    /// Select an existing scene object by position.
    ObjectSelected(
        /// Zero-based index into the displayed object list.
        u16,
    ),
    /// Activate a class from the document catalog.
    ClassSelected(
        /// Zero-based category to make current.
        u16,
    ),
    /// Stage text for a new category.
    CategoryDraftChanged(
        /// Proposed name before conversion to bounded annotation text.
        String,
    ),
    /// Submit the drafted category name for creation.
    CategoryApplied,
    /// Stage an enabled flag without submitting an edit.
    SelectedObjectEnabled(
        /// Proposed state retained until application or selection change.
        bool,
    ),
    /// Submit a category and the staged enabled flag together.
    SelectedObjectApplied(
        /// Catalog index to assign to the selected object.
        u16,
    ),
    /// Choose the spline knot to inspect.
    SplineSelected(
        /// Zero-based segment index in the selected shape.
        u16,
    ),
    /// Select which spline handle supplies the coordinate drafts.
    HandleSelected(
        /// Incoming or outgoing role requested by the picker.
        AnnotationHandleRole,
    ),
    /// Stage a new relationship between knot handles.
    HandleModeChanged(
        /// Mode sent with the next handle edit.
        AnnotationSplineHandleMode,
    ),
    /// Edit the horizontal coordinate without parsing it yet.
    HandleXChanged(
        /// Proposed horizontal position in image space.
        String,
    ),
    /// Edit the vertical coordinate without parsing it yet.
    HandleYChanged(
        /// Proposed vertical position in image space.
        String,
    ),
    /// Parse and submit both coordinates for the chosen handle.
    HandleApplied,
    /// Select a joint on the active skeleton.
    SkeletonSelected(
        /// Zero-based node position within the skeleton.
        u16,
    ),
    /// Set the edge state between two joints.
    SkeletonConnection {
        /// Selected joint anchoring the edge change.
        first: u16,
        /// Other joint identified by the activated row.
        second: u16,
        /// Whether the edge should exist after the change.
        connected: bool,
    },
    /// Request a cleanup operation on mask geometry.
    MaskCleanup(
        /// Cleanup algorithm submitted with the generated default mask radius.
        crate::generated::AnnotationMaskCleanup,
    ),
    /// Set sampling on both available mask color drafts.
    MaskSamplingChanged(
        /// New sampling flag shared by both ranges.
        bool,
    ),
    /// Replace one component of a mask color draft.
    MaskChannelChanged {
        /// Choose the supported range when true and the unsupported range otherwise.
        supported: bool,
        /// Identify the color within the selected range.
        member: AnnotationColorRangeMember,
        /// Identify the component to update within that color.
        channel: AnnotationColorChannel,
        /// Unparsed component text retained until application.
        value: String,
    },
    /// Parse and submit both mask ranges together.
    MaskColorsRequested,
    /// Clear objects from an open document.
    SceneResetRequested,
    /// Request reversal of the last document edit.
    UndoRequested,
    /// Reapply a previously reversed document edit.
    RedoRequested,
    /// Ask the application to cancel ongoing annotation work.
    StopRequested,
}

/// Work requiring parent dispatch after local inspector updates.
#[derive(Debug, Clone)]
pub(super) enum Outcome {
    /// Submit a completed native document edit.
    EditRequested(
        /// Typed edit constructed from the current controls.
        AnnotationEditRequest,
    ),
    /// Pass a radius change to the settings owner.
    BrushRadiusChanged(
        /// Brush size in pixels for immediate persistence.
        i32,
    ),
    /// Forward cancellation without constructing a document edit.
    StopRequested,
}

/// Editable mask colors stored as text until submission.
#[derive(Debug, Clone)]
pub struct ColorRangeDraft {
    /// Channel text indexed first by range member and then by channel.
    fields: [[String; AnnotationColorChannel::ALL.len()]; AnnotationColorRangeMember::ALL.len()],
    /// Sampling preference included when converting the draft.
    sampling: bool,
}

impl ColorRangeDraft {
    /// Initialize every channel from an installed color range.
    fn from_generated(value: &AnnotationColorRange) -> Self {
        Self {
            fields: std::array::from_fn(|row| {
                let color = AnnotationColorRangeMember::ALL[row].get(value);
                std::array::from_fn(|column| {
                    AnnotationColorChannel::ALL[column].get(color).to_string()
                })
            }),
            sampling: value.sampling,
        }
    }

    /// Borrow the text for one member and channel.
    pub(super) fn text(
        &self,
        member: AnnotationColorRangeMember,
        channel: AnnotationColorChannel,
    ) -> &str {
        &self.fields[member as usize][channel as usize]
    }

    /// Copy the native range and apply parsed channels, returning nothing on parse failure.
    fn generated(&self, current: &AnnotationColorRange) -> Option<AnnotationColorRange> {
        let mut range = current.clone();
        for &member in AnnotationColorRangeMember::ALL {
            let color = member.get_mut(&mut range);
            for &channel in AnnotationColorChannel::ALL {
                *channel.get_mut(color) = self.text(member, channel).parse().ok()?;
            }
        }
        range.sampling = self.sampling;
        Some(range)
    }
}

/// Maintains property drafts across updates to the current selection.
#[derive(Debug)]
pub(super) struct Component {
    /// Object index last reconciled with the installed snapshot.
    selected_object: Option<u16>,
    /// Validated knot index within the selected spline.
    selected_element: Option<u16>,
    /// Handle supplying the current coordinate drafts.
    selected_role: Option<AnnotationHandleRole>,
    /// Unsubmitted class name cleared when the object changes.
    pub category_draft: String,
    /// Enabled flag staged for the next selected-object edit.
    pub selected_enabled: bool,
    /// Horizontal coordinate awaiting parsing as a floating-point value.
    pub handle_x_draft: String,
    /// Vertical coordinate awaiting parsing as a floating-point value.
    pub handle_y_draft: String,
    /// Proposed knot mode retained alongside both coordinates.
    pub handle_mode: AnnotationSplineHandleMode,
    /// Supported mask colors while a mask is selected.
    pub mask_sup_draft: Option<ColorRangeDraft>,
    /// Unsupported mask colors while a mask is selected.
    pub mask_nosup_draft: Option<ColorRangeDraft>,
    /// Preserve the staged enabled flag until acknowledged or replaced.
    selected_enabled_dirty: bool,
    /// Protect local coordinates and mode during snapshot refresh.
    handle_dirty: bool,
    /// Preserve pending color changes until the installed ranges agree.
    mask_dirty: bool,
}

impl Default for Component {
    /// Start with no selection, empty drafts and corner handle mode.
    fn default() -> Self {
        Self {
            selected_object: None,
            selected_element: None,
            selected_role: None,
            category_draft: String::new(),
            selected_enabled: true,
            handle_x_draft: String::new(),
            handle_y_draft: String::new(),
            handle_mode: AnnotationSplineHandleMode::Corner,
            mask_sup_draft: None,
            mask_nosup_draft: None,
            selected_enabled_dirty: false,
            handle_dirty: false,
            mask_dirty: false,
        }
    }
}

impl Component {
    /// Stage local changes or return an edit, reporting invalid targets and malformed values.
    pub(super) fn update(
        &mut self,
        model: &crate::view_model::AnnotationModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let edit = match message {
            Message::TextFocused => return Ok(None),
            Message::ClassSelected(category) => {
                AnnotationEdit::AnnotationClassEdit(crate::generated::AnnotationClassEdit {
                    category,
                })
            }
            Message::ToolSelected(tool) => {
                AnnotationEdit::AnnotationToolEdit(crate::generated::AnnotationToolEdit { tool })
            }
            Message::Sidebar(command) => {
                AnnotationEdit::AnnotationSidebarEdit(crate::generated::AnnotationSidebarEdit {
                    command,
                })
            }
            Message::HoldChanged(enabled) => {
                AnnotationEdit::AnnotationHoldEdit(crate::generated::AnnotationHoldEdit { enabled })
            }
            Message::BrushRadiusChanged(value) => {
                return Ok(Some(Outcome::BrushRadiusChanged(value)));
            }
            Message::ObjectSelected(object) => {
                AnnotationEdit::AnnotationObjectEdit(crate::generated::AnnotationObjectEdit {
                    object,
                })
            }
            Message::CategoryDraftChanged(value) => {
                self.category_draft = value;
                return Ok(None);
            }
            Message::CategoryApplied => {
                AnnotationEdit::AnnotationCategoryEdit(crate::generated::AnnotationCategoryEdit {
                    category: crate::generated::AnnotationText::try_from(
                        self.category_draft.as_str(),
                    )?,
                })
            }
            Message::SelectedObjectEnabled(enabled) => {
                self.selected_enabled = enabled;
                self.mark_selected_enabled_dirty();
                return Ok(None);
            }
            Message::SelectedObjectApplied(category) => {
                AnnotationEdit::AnnotationSelectedObjectEdit(
                    crate::generated::AnnotationSelectedObjectEdit {
                        category,
                        enabled: self.selected_enabled,
                    },
                )
            }
            Message::SplineSelected(segment) => {
                AnnotationEdit::AnnotationSplineEdit(crate::generated::AnnotationSplineEdit {
                    segment,
                })
            }
            Message::HandleSelected(role) => {
                self.select_handle(model, role);
                return Ok(None);
            }
            Message::HandleModeChanged(mode) => {
                self.handle_mode = mode;
                self.mark_handle_dirty();
                return Ok(None);
            }
            Message::HandleXChanged(value) => {
                self.handle_x_draft = value;
                self.mark_handle_dirty();
                return Ok(None);
            }
            Message::HandleYChanged(value) => {
                self.handle_y_draft = value;
                self.mark_handle_dirty();
                return Ok(None);
            }
            Message::HandleApplied => {
                return self
                    .handle_edit(model)
                    .map(|request| Some(Outcome::EditRequested(request)))
                    .ok_or_else(|| {
                        "Select a spline handle and enter valid coordinates before applying it."
                            .to_owned()
                    });
            }
            Message::SkeletonSelected(joint) => {
                AnnotationEdit::AnnotationSkeletonEdit(crate::generated::AnnotationSkeletonEdit {
                    joint,
                })
            }
            Message::SkeletonConnection {
                first,
                second,
                connected,
            } => AnnotationEdit::AnnotationSkeletonConnectionEdit(
                crate::generated::AnnotationSkeletonConnectionEdit {
                    first,
                    second,
                    connected,
                },
            ),
            Message::MaskCleanup(operation) => AnnotationEdit::AnnotationMaskCleanupEdit(
                crate::generated::AnnotationMaskCleanupEdit {
                    operation,
                    radius: crate::generated::default_uimaskcleanupradius().unwrap() as u16,
                },
            ),
            Message::MaskSamplingChanged(value) => {
                if let (Some(sup), Some(nosup)) =
                    (&mut self.mask_sup_draft, &mut self.mask_nosup_draft)
                {
                    sup.sampling = value;
                    nosup.sampling = value;
                }
                self.mark_mask_dirty();
                return Ok(None);
            }
            Message::MaskChannelChanged {
                supported,
                member,
                channel,
                value,
            } => {
                let draft = if supported {
                    &mut self.mask_sup_draft
                } else {
                    &mut self.mask_nosup_draft
                };
                let Some(draft) = draft.as_mut() else {
                    return Err("Select a mask object before editing its colors.".to_owned());
                };
                draft.fields[member as usize][channel as usize] = value;
                self.mark_mask_dirty();
                return Ok(None);
            }
            Message::MaskColorsRequested => {
                return self
                    .mask_colors_edit(model)
                    .map(|request| Some(Outcome::EditRequested(request)))
                    .ok_or_else(|| {
                        "Select a mask object before changing its color sampling.".to_owned()
                    });
            }
            Message::SceneResetRequested => {
                model.snapshot.as_ref().ok_or_else(|| {
                    "Open an annotation document before resetting its objects.".to_owned()
                })?;
                AnnotationEdit::AnnotationSceneEdit(crate::generated::AnnotationSceneEdit {})
            }
            Message::UndoRequested => {
                AnnotationEdit::AnnotationUndoEdit(crate::generated::AnnotationUndoEdit {})
            }
            Message::RedoRequested => {
                AnnotationEdit::AnnotationRedoEdit(crate::generated::AnnotationRedoEdit {})
            }
            Message::StopRequested => return Ok(Some(Outcome::StopRequested)),
        };
        Ok(Some(Outcome::EditRequested(AnnotationEditRequest { edit })))
    }

    /// Reconcile drafts with valid selections, resetting everything on document loss.
    pub(super) fn rebase(&mut self, model: &crate::view_model::AnnotationModel) {
        let Some(snapshot) = model.snapshot.as_ref() else {
            *self = Self::default();
            return;
        };
        let selection = snapshot
            .ui
            .editor
            .selectedobject
            .filter(|index| usize::from(*index) < snapshot.ui.scene.objects.len());
        let object = selection.and_then(|index| snapshot.ui.scene.objects.get(usize::from(index)));
        let segment = snapshot.ui.editor.selectedsplinesegment.filter(|index| {
            object.is_some_and(|object| {
                object.shape == AnnotationShape::Spline
                    && usize::from(*index) < object.splineknots.len()
            })
        });
        let object_changed = selection != self.selected_object;
        let segment_changed = segment != self.selected_element;
        if object_changed {
            self.selected_role = None;
            self.selected_enabled_dirty = false;
            self.mask_dirty = false;
            self.handle_dirty = false;
            self.category_draft.clear();
        } else if segment_changed {
            self.selected_role = None;
            self.handle_dirty = false;
        }
        self.selected_object = selection;
        self.selected_element = segment;
        let Some(object) = object else {
            self.selected_enabled = true;
            self.mask_sup_draft = None;
            self.mask_nosup_draft = None;
            self.clear_handle();
            return;
        };
        if !self.selected_enabled_dirty || object.enabled == self.selected_enabled {
            self.selected_enabled = object.enabled;
            self.selected_enabled_dirty = false;
        }
        if object.shape == AnnotationShape::Mask {
            if !self.mask_dirty
                || self
                    .mask_colors(object)
                    .is_some_and(|edit| edit.sup == object.sup && edit.nosup == object.nosup)
            {
                self.mask_sup_draft = Some(ColorRangeDraft::from_generated(&object.sup));
                self.mask_nosup_draft = Some(ColorRangeDraft::from_generated(&object.nosup));
                self.mask_dirty = false;
            }
        } else {
            self.mask_sup_draft = None;
            self.mask_nosup_draft = None;
            self.mask_dirty = false;
        }
        self.reconcile_handle(object);
    }

    /// Reset coordinate drafts, corner mode and local edit tracking.
    fn clear_handle(&mut self) {
        self.handle_x_draft.clear();
        self.handle_y_draft.clear();
        self.handle_mode = AnnotationSplineHandleMode::Corner;
        self.handle_dirty = false;
    }

    /// Refresh clean or acknowledged handle values from the selected knot.
    fn reconcile_handle(&mut self, object: &AnnotationObject) {
        let Some((knot, role)) = self
            .selected_element
            .and_then(|index| object.splineknots.get(usize::from(index)))
            .zip(self.selected_role)
        else {
            if self.selected_role.is_none() {
                self.clear_handle();
            }
            return;
        };
        let handle = match role {
            AnnotationHandleRole::SplineInHandle => &knot.in_,
            AnnotationHandleRole::SplineOutHandle => &knot.out,
            _ => return,
        };
        let staged = (
            self.handle_x_draft.parse::<f32>().ok(),
            self.handle_y_draft.parse::<f32>().ok(),
            self.handle_mode,
        );
        if !self.handle_dirty || staged == (Some(handle.point.x), Some(handle.point.y), knot.mode) {
            self.handle_x_draft = handle.point.x.to_string();
            self.handle_y_draft = handle.point.y.to_string();
            self.handle_mode = knot.mode;
            self.handle_dirty = false;
        }
    }

    /// Borrow the selected object and index if still present.
    pub fn selected_object<'a>(
        &self,
        model: &'a crate::view_model::AnnotationModel,
    ) -> Option<(u16, &'a AnnotationObject)> {
        let index = self.selected_object?;
        model
            .snapshot
            .as_ref()?
            .ui
            .scene
            .objects
            .get(usize::from(index))
            .map(|object| (index, object))
    }

    /// Return the segment only for an in-range spline knot.
    pub fn selected_spline_segment(
        &self,
        model: &crate::view_model::AnnotationModel,
    ) -> Option<u16> {
        let (_, object) = self.selected_object(model)?;
        let segment = self.selected_element?;
        (object.shape == AnnotationShape::Spline && usize::from(segment) < object.splineknots.len())
            .then_some(segment)
    }

    /// Borrow the selection only when its geometry matches.
    pub fn selected_shape<'a>(
        &self,
        model: &'a crate::view_model::AnnotationModel,
        shape: AnnotationShape,
    ) -> Option<&'a AnnotationObject> {
        self.selected_object(model)
            .map(|(_, object)| object)
            .filter(|object| object.shape == shape)
    }

    /// Read the supported range’s sampling flag or default to false.
    pub fn mask_sampling(&self) -> bool {
        self.mask_sup_draft
            .as_ref()
            .is_some_and(|draft| draft.sampling)
    }

    /// Retain only incoming or outgoing spline roles and refresh their coordinates.
    pub fn select_handle(
        &mut self,
        model: &crate::view_model::AnnotationModel,
        role: AnnotationHandleRole,
    ) {
        self.selected_role = matches!(
            role,
            AnnotationHandleRole::SplineInHandle | AnnotationHandleRole::SplineOutHandle
        )
        .then_some(role);
        if let Some((_, object)) = self.selected_object(model) {
            self.reconcile_handle(object);
        }
    }

    /// Build a pointer target from the current object and applicable spline details.
    pub fn pointer_target(
        &self,
        model: &crate::view_model::AnnotationModel,
    ) -> AnnotationPointerTarget {
        let Some((object, selected)) = self.selected_object(model) else {
            return AnnotationPointerTarget {
                object: None,
                element: None,
                role: None,
            };
        };
        let element = self.selected_spline_segment(model);
        if selected.shape == AnnotationShape::Spline
            && matches!(
                self.selected_role,
                Some(AnnotationHandleRole::SplineInHandle | AnnotationHandleRole::SplineOutHandle)
            )
        {
            return AnnotationPointerTarget {
                object: Some(object),
                element,
                role: self.selected_role,
            };
        }
        AnnotationPointerTarget {
            object: Some(object),
            element: None,
            role: None,
        }
    }

    /// Require an object, a knot and an editable role together.
    pub fn handle_target_available(&self, model: &crate::view_model::AnnotationModel) -> bool {
        let target = self.pointer_target(model);
        target.object.is_some() && target.element.is_some() && target.role.is_some()
    }

    /// Build a handle edit when a role and two parseable coordinates exist.
    pub fn handle_edit(
        &self,
        model: &crate::view_model::AnnotationModel,
    ) -> Option<AnnotationEditRequest> {
        let target = self.pointer_target(model);
        Some(AnnotationEditRequest {
            edit: AnnotationEdit::AnnotationSplineHandleEdit(AnnotationSplineHandleEdit {
                handle: target.role?,
                mode: self.handle_mode,
                point: AnnotationPoint {
                    x: self.handle_x_draft.parse().ok()?,
                    y: self.handle_y_draft.parse().ok()?,
                },
            }),
        })
    }

    /// Require a selected mask and two convertible color drafts.
    pub fn mask_colors_edit(
        &self,
        model: &crate::view_model::AnnotationModel,
    ) -> Option<AnnotationEditRequest> {
        let (_, object) = self.selected_object(model)?;
        (object.shape == AnnotationShape::Mask).then_some(())?;
        Some(AnnotationEditRequest {
            edit: AnnotationEdit::AnnotationMaskColorsEdit(self.mask_colors(object)?),
        })
    }

    /// Parse both ranges against the object’s existing color values.
    fn mask_colors(&self, object: &AnnotationObject) -> Option<AnnotationMaskColorsEdit> {
        Some(AnnotationMaskColorsEdit {
            sup: self.mask_sup_draft.as_ref()?.generated(&object.sup)?,
            nosup: self.mask_nosup_draft.as_ref()?.generated(&object.nosup)?,
        })
    }

    /// Keep a local enabled change across unrelated refreshes.
    pub fn mark_selected_enabled_dirty(&mut self) {
        self.selected_enabled_dirty = true;
    }

    /// Preserve handle changes until the selected geometry catches up.
    pub fn mark_handle_dirty(&mut self) {
        self.handle_dirty = true;
    }

    /// Preserve both color drafts across unrelated document updates.
    pub fn mark_mask_dirty(&mut self) {
        self.mask_dirty = true;
    }

    #[cfg(test)]
    pub(super) fn stage_component_reset_fixture(&mut self) {
        let range = ColorRangeDraft {
            fields: std::array::from_fn(|row| {
                std::array::from_fn(|column| {
                    (901 + row * AnnotationColorChannel::ALL.len() + column).to_string()
                })
            }),
            sampling: true,
        };
        self.selected_object = Some(u16::MAX);
        self.selected_element = Some(u16::MAX);
        self.selected_role = Some(AnnotationHandleRole::SplineInHandle);
        self.category_draft = "stale-category".into();
        self.selected_enabled = false;
        self.handle_x_draft = "stale-x".into();
        self.handle_y_draft = "stale-y".into();
        self.handle_mode = AnnotationSplineHandleMode::Mirrored;
        self.mask_sup_draft = Some(range.clone());
        self.mask_nosup_draft = Some(range);
        self.selected_enabled_dirty = true;
        self.handle_dirty = true;
        self.mask_dirty = true;
    }

    #[cfg(test)]
    pub(super) fn has_component_reset_fixture(&self) -> bool {
        self.selected_object == Some(u16::MAX)
            || self.selected_element == Some(u16::MAX)
            || self.category_draft == "stale-category"
            || self.handle_x_draft == "stale-x"
            || self.handle_y_draft == "stale-y"
    }

    #[cfg(test)]
    pub(super) fn is_default_projection(&self) -> bool {
        self.selected_object.is_none()
            && self.selected_element.is_none()
            && self.selected_role.is_none()
            && self.category_draft.is_empty()
            && self.selected_enabled
            && self.handle_x_draft.is_empty()
            && self.handle_y_draft.is_empty()
            && self.handle_mode == AnnotationSplineHandleMode::Corner
            && self.mask_sup_draft.is_none()
            && self.mask_nosup_draft.is_none()
            && !self.selected_enabled_dirty
            && !self.handle_dirty
            && !self.mask_dirty
    }
}

/// Object list borrowing one installed annotation scene.
pub(crate) struct Objects<'a> {
    /// Editor and catalog facts used to build each row.
    state: &'a crate::generated::AnnotationUiState,
    /// Optional zero-based object selection from the editor.
    pub(crate) selected: Option<usize>,
    /// Number of rows available for navigation.
    pub(crate) count: usize,
}

/// One selectable shape with its label, color and state.
pub(crate) struct ObjectRow<'a> {
    /// Zero-based scene position sent on activation.
    pub(crate) index: u16,
    /// One-based position displayed to the user.
    pub(crate) ordinal: usize,
    /// Class label when the object’s category resolves.
    pub(crate) category: Option<&'a str>,
    /// Display color when the category has a palette entry.
    pub(crate) swatch: Option<iced::Color>,
    /// Geometry kind used to distinguish object types.
    pub(crate) shape: AnnotationShape,
    /// The installed object participates in the scene.
    pub(crate) enabled: bool,
    /// This row corresponds to the editor’s current object.
    pub(crate) selected: bool,
}

impl<'a> Objects<'a> {
    /// Capture scene length and selection for list rendering.
    pub(super) fn new(state: &'a crate::generated::AnnotationUiState) -> Self {
        Self {
            state,
            selected: state.editor.selectedobject.map(usize::from),
            count: state.scene.objects.len(),
        }
    }

    /// Yield scene objects in order with optional catalog labels and colors.
    pub(crate) fn iter(&self) -> impl Iterator<Item = ObjectRow<'a>> {
        self.state
            .scene
            .objects
            .iter()
            .enumerate()
            .map(|(index, object)| {
                let category = object.category as usize;
                ObjectRow {
                    index: index as u16,
                    ordinal: index + 1,
                    category: self
                        .state
                        .scene
                        .categories
                        .get(category)
                        .map(|name| name.value.as_str()),
                    swatch: swatch(self.state, category),
                    shape: object.shape,
                    enabled: object.enabled,
                    selected: self.selected == Some(index),
                }
            })
    }
}

/// Convert the indexed palette entry to an Iced color when present.
pub(super) fn swatch(
    state: &crate::generated::AnnotationUiState,
    index: usize,
) -> Option<iced::Color> {
    state
        .scene
        .palette
        .get(index)
        .map(crate::presentation_surface::labels::class_color)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::annotation::{properties, tests::Controls};
    use crate::view_model::AnnotationModel;

    fn color(hue: f32, saturation: f32, value: f32) -> crate::generated::AnnotationColor {
        crate::generated::AnnotationColor {
            hue,
            saturation,
            value,
        }
    }

    fn object(shape: AnnotationShape, enabled: bool) -> AnnotationObject {
        let point = AnnotationPoint { x: 1.0, y: 2.0 };
        AnnotationObject {
            name: crate::generated::AnnotationText::try_from("object").unwrap(),
            shape,
            box_: crate::generated::AnnotationBox {
                first: point.clone(),
                second: point.clone(),
            },
            point: point.clone(),
            mask: crate::generated::AnnotationMask {
                runs: Vec::new(),
                cleanupradius: 0,
                cleanup: crate::generated::AnnotationMaskCleanup::LargestComponent,
                present: shape == AnnotationShape::Mask,
            },
            sup: AnnotationColorRange {
                center: color(10.0, 0.11, 0.12),
                minus: color(20.0, 0.21, 0.22),
                plus: color(30.0, 0.31, 0.32),
                sampling: true,
            },
            nosup: AnnotationColorRange {
                center: color(40.0, 0.41, 0.42),
                minus: color(50.0, 0.51, 0.52),
                plus: color(60.0, 0.61, 0.62),
                sampling: false,
            },
            maskpoints: Vec::new(),
            splineknots: vec![crate::generated::AnnotationSplineKnot {
                point,
                in_: crate::generated::AnnotationSplineHandle {
                    point: AnnotationPoint { x: 3.0, y: 4.0 },
                    enabled: true,
                },
                out: crate::generated::AnnotationSplineHandle {
                    point: AnnotationPoint { x: 5.0, y: 6.0 },
                    enabled: true,
                },
                mode: AnnotationSplineHandleMode::Smooth,
            }],
            skeletonnodes: Vec::new(),
            skeletonedges: Vec::new(),
            category: 0,
            splineclosed: false,
            enabled,
        }
    }

    fn model_with_objects() -> crate::view_model::AnnotationModel {
        let mut snapshot = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Annotation(value) => Some(value),
                _ => None,
            })
            .unwrap();
        snapshot.revision = 1;
        snapshot.ui.scene.objects = vec![
            object(AnnotationShape::Mask, true),
            object(AnnotationShape::Spline, false),
        ];
        snapshot.ui.editor.selectedobject = Some(0);
        let mut model = crate::view_model::AnnotationModel::default();
        model.snapshot = Some(snapshot);
        model
    }

    #[test]
    fn mask_drafts_submit_all_channels_and_rebase_on_matching_native_ranges() {
        let mut model = model_with_objects();
        let mut inspector = Component::default();
        let mut controls = Controls::new(265.0);
        inspector.rebase(&model);
        let object = &model.snapshot.as_ref().unwrap().ui.scene.objects[0];
        let mut expected = AnnotationMaskColorsEdit {
            sup: object.sup.clone(),
            nosup: object.nosup.clone(),
        };
        let submit = |inspector: &mut Component, model: &crate::view_model::AnnotationModel| {
            let Some(Outcome::EditRequested(request)) = inspector
                .update(model, Message::MaskColorsRequested)
                .unwrap()
            else {
                panic!("expected a mask edit request")
            };
            let AnnotationEdit::AnnotationMaskColorsEdit(edit) = request.edit else {
                panic!("expected mask colors")
            };
            edit
        };
        assert_eq!(submit(&mut inspector, &model), expected);
        for (supported, name, range) in [
            (true, "sup", &mut expected.sup),
            (false, "nosup", &mut expected.nosup),
        ] {
            for &member in AnnotationColorRangeMember::ALL {
                for &channel in AnnotationColorChannel::ALL {
                    let field = channel.get_mut(member.get_mut(range));
                    *field /= 2.0;
                    let id = format!("annotation.mask.{name}.{member:?}.{channel:?}");
                    let value = field.to_string();
                    let messages = controls.input(
                        properties::view(&inspector, &model, true, false),
                        &id,
                        Some(value.clone()),
                    );
                    let [
                        Message::TextFocused,
                        Message::MaskChannelChanged {
                            supported: actual_range,
                            member: actual_member,
                            channel: actual_channel,
                            value: actual_value,
                        },
                    ] = messages.as_slice()
                    else {
                        panic!("expected focus and one edit at {id}, got {messages:?}");
                    };
                    assert_eq!(
                        (*actual_range, *actual_member, *actual_channel, actual_value),
                        (supported, member, channel, &value),
                        "{id}"
                    );
                    for message in messages {
                        assert!(inspector.update(&model, message).unwrap().is_none());
                    }
                }
            }
        }
        assert_eq!(submit(&mut inspector, &model), expected);
        let member = AnnotationColorRangeMember::Plus;
        let channel = AnnotationColorChannel::Value;
        let change = |value: &str| Message::MaskChannelChanged {
            supported: false,
            member,
            channel,
            value: value.into(),
        };
        for value in ["", "invalid"] {
            inspector.update(&model, change(value)).unwrap();
            inspector.rebase(&model);
            assert_eq!(
                inspector
                    .mask_nosup_draft
                    .as_ref()
                    .unwrap()
                    .text(member, channel),
                value
            );
            assert!(
                inspector
                    .update(&model, Message::MaskColorsRequested)
                    .is_err()
            );
        }
        expected.nosup.plus.value = 0.625;
        inspector.update(&model, change("0.6250")).unwrap();
        assert_eq!(submit(&mut inspector, &model), expected);

        model.snapshot.as_mut().unwrap().ui.scene.objects[0].sup = expected.sup.clone();
        inspector.rebase(&model);
        assert!(inspector.mask_dirty);
        let snapshot = model.snapshot.as_mut().unwrap();
        snapshot.revision += 1;
        snapshot.ui.scene.objects[0].nosup = expected.nosup.clone();
        inspector.rebase(&model);
        assert!(!inspector.mask_dirty);
        assert_eq!(
            inspector
                .mask_nosup_draft
                .as_ref()
                .unwrap()
                .text(member, channel),
            "0.625"
        );
        assert_eq!(submit(&mut inspector, &model), expected);
        for sampling in [false, true] {
            inspector
                .update(&model, Message::MaskSamplingChanged(sampling))
                .unwrap();
            let edit = submit(&mut inspector, &model);
            assert_eq!(
                (edit.sup.sampling, edit.nosup.sampling),
                (sampling, sampling)
            );
        }
    }

    #[test]
    fn spline_buttons_select_the_knot_and_stage_only_the_chosen_handle() {
        use AnnotationHandleRole::{SplineInHandle, SplineOutHandle};
        let mut model = model_with_objects();
        let mut inspector = Component::default();
        let mut controls = Controls::new(265.0);
        inspector.rebase(&model);
        let mask = controls.inspect(properties::view(&inspector, &model, true, false));
        assert!(mask.region_width("annotation.knot.0").is_none());

        let ui = &mut model.snapshot.as_mut().unwrap().ui;
        ui.editor.selectedobject = Some(1);
        let knots = &mut ui.scene.objects[1].splineknots;
        let mut other = knots[0].clone();
        other.in_.point = AnnotationPoint { x: 7.0, y: 8.0 };
        other.out.point = AnnotationPoint { x: 9.0, y: 10.0 };
        knots.push(other.clone());
        inspector.rebase(&model);
        let spline = controls.inspect(properties::view(&inspector, &model, true, false));
        assert!(
            spline
                .private_field_bounds(Some("annotation.mask.sup.Center.Hue"))
                .is_none()
        );
        let mut click = |inspector: &Component, model: &AnnotationModel, enabled, id: &str| {
            controls.click(properties::view(inspector, model, enabled, false), id)
        };
        let knot = "annotation.knot.1";
        let incoming = "annotation.handle.SplineInHandle";
        let mirrored = "annotation.handle.mode.Mirrored";
        assert!(click(&inspector, &model, false, knot).is_none());
        assert!(click(&inspector, &model, false, incoming).is_none());
        let message = click(&inspector, &model, true, knot).unwrap();
        let Some(Outcome::EditRequested(request)) = inspector.update(&model, message).unwrap()
        else {
            panic!("knot selection did not request a native edit");
        };
        assert!(matches!(
            request.edit,
            AnnotationEdit::AnnotationSplineEdit(edit) if edit.segment == 1
        ));
        assert!(click(&inspector, &model, true, mirrored).is_none());
        model
            .snapshot
            .as_mut()
            .unwrap()
            .ui
            .editor
            .selectedsplinesegment = Some(1);
        inspector.rebase(&model);
        assert!(click(&inspector, &model, true, mirrored).is_none());
        for (id, role, point) in [
            (incoming, SplineInHandle, other.in_.point),
            (
                "annotation.handle.SplineOutHandle",
                SplineOutHandle,
                other.out.point.clone(),
            ),
        ] {
            let message = click(&inspector, &model, true, id).unwrap();
            assert!(inspector.update(&model, message).unwrap().is_none());
            assert_eq!(
                inspector.pointer_target(&model),
                AnnotationPointerTarget {
                    object: Some(1),
                    element: Some(1),
                    role: Some(role)
                }
            );
            assert_eq!(inspector.handle_x_draft, point.x.to_string());
            assert_eq!(inspector.handle_y_draft, point.y.to_string());
        }
        assert!(click(&inspector, &model, false, mirrored).is_none());
        for &mode in crate::generated::ANNOTATION_SPLINE_HANDLE_MODE_VALUES {
            let id = format!("annotation.handle.mode.{mode:?}");
            let message = click(&inspector, &model, true, &id).unwrap();
            assert!(inspector.update(&model, message).unwrap().is_none());
            let Some(Outcome::EditRequested(request)) =
                inspector.update(&model, Message::HandleApplied).unwrap()
            else {
                panic!("missing handle edit");
            };
            assert_eq!(
                request.edit,
                AnnotationEdit::AnnotationSplineHandleEdit(AnnotationSplineHandleEdit {
                    handle: SplineOutHandle,
                    point: other.out.point.clone(),
                    mode,
                })
            );
        }
    }

    #[test]
    fn selection_change_rebases_mask_and_handle_drafts() {
        let mut model = model_with_objects();
        let mut inspector = Component::default();
        inspector.rebase(&model);
        assert_eq!(
            inspector.selected_object(&model).map(|(index, _)| index),
            Some(0)
        );
        let member = AnnotationColorRangeMember::Center;
        let channel = AnnotationColorChannel::Hue;
        inspector
            .update(
                &model,
                Message::MaskChannelChanged {
                    supported: true,
                    member,
                    channel,
                    value: "77".into(),
                },
            )
            .unwrap();
        inspector.rebase(&model);
        assert_eq!(
            inspector
                .mask_sup_draft
                .as_ref()
                .unwrap()
                .text(member, channel),
            "77"
        );

        let snapshot = model.snapshot.as_mut().unwrap();
        snapshot.revision += 1;
        snapshot.ui.editor.selectedobject = Some(1);
        snapshot.ui.editor.selectedsplinesegment = Some(0);
        inspector.rebase(&model);
        assert!(inspector.mask_sup_draft.is_none());
        inspector.select_handle(&model, AnnotationHandleRole::SplineInHandle);
        inspector.handle_x_draft = "13".into();
        inspector.handle_y_draft = "17".into();
        inspector.handle_mode = AnnotationSplineHandleMode::Mirrored;
        inspector.mark_handle_dirty();
        let AnnotationEdit::AnnotationSplineHandleEdit(edit) =
            inspector.handle_edit(&model).unwrap().edit
        else {
            panic!("typed handle edit")
        };
        assert_eq!(edit.point, AnnotationPoint { x: 13.0, y: 17.0 });
    }

    #[test]
    fn matching_authoritative_values_clear_dirt_and_reconnect_clears_selection() {
        let model = model_with_objects();
        let mut inspector = Component::default();
        inspector.rebase(&model);
        inspector.selected_enabled = false;
        inspector.mark_selected_enabled_dirty();
        inspector.rebase(&model);
        assert!(!inspector.selected_enabled);

        let mut acknowledged = model.clone();
        acknowledged.snapshot.as_mut().unwrap().revision += 1;
        acknowledged.snapshot.as_mut().unwrap().ui.scene.objects[0].enabled = false;
        inspector.rebase(&acknowledged);
        assert!(!inspector.selected_enabled_dirty);

        inspector.rebase(&crate::view_model::AnnotationModel::default());
        assert!(inspector.selected_object.is_none());
        assert!(inspector.mask_sup_draft.is_none());
    }

    #[test]
    fn complete_generated_edit_vocabulary_emits_typed_outcomes() {
        let model = crate::view_model::AnnotationModel::default();
        let mut inspector = Component::default();
        for command in crate::generated::ANNOTATION_SIDEBAR_COMMAND_VALUES {
            assert!(matches!(
                inspector
                    .update(&model, Message::Sidebar(*command))
                    .unwrap(),
                Some(Outcome::EditRequested(_))
            ));
        }
        for tool in crate::generated::ANNOTATION_TOOL_VALUES {
            assert!(matches!(
                inspector
                    .update(&model, Message::ToolSelected(*tool))
                    .unwrap(),
                Some(Outcome::EditRequested(_))
            ));
        }
        for message in [
            Message::HoldChanged(true),
            Message::ObjectSelected(0),
            Message::SplineSelected(0),
            Message::SkeletonSelected(0),
            Message::UndoRequested,
            Message::RedoRequested,
        ] {
            assert!(matches!(
                inspector.update(&model, message).unwrap(),
                Some(Outcome::EditRequested(_))
            ));
        }
    }

    #[test]
    fn selected_object_and_category_use_generated_payload_policies() {
        let model = crate::view_model::AnnotationModel::default();
        let mut inspector = Component::default();
        inspector.selected_enabled = false;
        let Some(Outcome::EditRequested(request)) = inspector
            .update(&model, Message::SelectedObjectApplied(7))
            .unwrap()
        else {
            panic!("selected object edit");
        };
        let AnnotationEdit::AnnotationSelectedObjectEdit(edit) = request.edit else {
            panic!("typed selected object edit");
        };
        assert_eq!(edit.category, 7);
        assert!(!edit.enabled);

        assert!(
            inspector
                .update(&model, Message::CategoryDraftChanged("new category".into()),)
                .unwrap()
                .is_none()
        );
        let Some(Outcome::EditRequested(request)) =
            inspector.update(&model, Message::CategoryApplied).unwrap()
        else {
            panic!("category edit");
        };
        let AnnotationEdit::AnnotationCategoryEdit(edit) = request.edit else {
            panic!("typed category edit");
        };
        assert_eq!(edit.category.size, 12);
        inspector.category_draft = "\n".into();
        assert!(inspector.update(&model, Message::CategoryApplied).is_err());
    }
}
