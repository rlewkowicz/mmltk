use super::renderer::{LinearBinding, SourceSampling};
use super::{AnnotationContent, DetailContent, FrameReady, PendingImage, Placement, Surface};
use crate::application_codec::FromApplicationValue;
use crate::generated::{self, WorkspaceImageProduct};
use std::{cell::RefCell, sync::Arc};

/// Paired product metadata and precomputed display information for one publication. Prepared caches
/// share the native allocation across pending and completed states.
#[derive(Clone, Default)]
pub(super) struct Content {
    /// Native image product represented by the published output.
    product: Option<WorkspaceImageProduct>,
    /// Embedded input product when a derived output also carries its source.
    source: Option<WorkspaceImageProduct>,
    /// Display-specific metadata and caption caches prepared for the publication.
    prepared: Prepared,
}
/// Mutually exclusive presentation payload selected from the native product.
#[derive(Clone, Default)]
enum Prepared {
    /// No specialized display preparation is attached.
    #[default]
    None,
    /// Explore atlas with prepared card and category information.
    Gallery(
        /// Shared gallery data retained across redraws.
        Arc<super::labels::GalleryContent>,
    ),
    /// Explore single-image view with its label context.
    Detail(
        /// Owned detail record with optional upscale metadata.
        DetailContent,
    ),
    /// Batch or Live inference result with prepared captions.
    Prediction(
        /// Shared object labels and source geometry for prediction display.
        Arc<super::labels::PredictionContent>,
    ),
    /// Validation samples with separate overlay layers.
    Validation(
        /// Shared prepared sample and label information.
        Arc<super::labels::ValidationContent>,
    ),
}
impl Content {
    /// Borrow the original frame and document facts for a supported viewer input.
    pub(super) fn viewer_source(
        &self,
    ) -> Option<(&generated::VisualFrame, &generated::VisualDocumentFacts)> {
        match &self.prepared {
            Prepared::Prediction(image) => Some((image.input_frame(), image.input_document())),
            Prepared::Validation(image) => Some((&image.metadata.frame, &image.metadata.document)),
            Prepared::Detail(image) => Some((&image.explore.frame, &image.explore.document)),
            _ => None,
        }
    }

    /// Borrow prepared gallery data only for an atlas publication.
    pub(super) fn gallery(&self) -> Option<&Arc<super::labels::GalleryContent>> {
        match &self.prepared {
            Prepared::Gallery(value) => Some(value),
            _ => None,
        }
    }
    /// Clone the prepared detail view when this content represents one image.
    pub(super) fn detail(&self) -> Option<DetailContent> {
        match &self.prepared {
            Prepared::Detail(value) => Some(value.clone()),
            _ => None,
        }
    }
    /// Wrap the direct annotation product for display, if present.
    pub(super) fn annotation(&self) -> Option<AnnotationContent> {
        match self.product.as_ref()? {
            WorkspaceImageProduct::Annotation(value) => Some(AnnotationContent {
                metadata: value.clone(),
            }),
            _ => None,
        }
    }
    /// Borrow prepared object content for prediction and Live products.
    pub(super) fn prediction(&self) -> Option<&Arc<super::labels::PredictionContent>> {
        match &self.prepared {
            Prepared::Prediction(value) => Some(value),
            _ => None,
        }
    }
    /// Borrow the prepared validation display when available.
    pub(super) fn validation(&self) -> Option<&Arc<super::labels::ValidationContent>> {
        match &self.prepared {
            Prepared::Validation(value) => Some(value),
            _ => None,
        }
    }
    /// Construct product and display metadata from an optional gallery, defaulting to empty
    /// content.
    pub(super) fn from_gallery(value: Option<Arc<super::labels::GalleryContent>>) -> Self {
        let Some(value) = value else {
            return Self::default();
        };
        Self {
            product: Some(WorkspaceImageProduct::Explore(value.metadata.clone())),
            source: None,
            prepared: Prepared::Gallery(value),
        }
    }
    #[cfg(test)]
    pub(super) fn from_detail(value: Option<DetailContent>) -> Self {
        let Some(value) = value else {
            return Self::default();
        };
        Self {
            product: Some(match &value.upscale {
                Some(upscale) => WorkspaceImageProduct::Upscale(upscale.clone()),
                None => WorkspaceImageProduct::Explore(value.explore.clone()),
            }),
            source: value
                .upscale
                .as_ref()
                .map(|_| WorkspaceImageProduct::Explore(value.explore.clone())),
            prepared: Prepared::Detail(value),
        }
    }
}

/// Physical offer paired with its logical product, sampling state and diagnostics.
#[derive(Clone)]
struct Image {
    /// Exact graphics receipt identifying this offer.
    frame: FrameReady,
    /// Optional typed source layout for direct sampling.
    sampling: Option<SourceSampling>,
    /// Single lazily created buffer binding shared by all draws of this publication.
    buffers: std::cell::OnceCell<LinearBinding>,
    /// Logical visual frame represented by the offer.
    product: generated::VisualFrame,
    /// Surface and prepared content available for sample admission.
    pending: PendingImage,
    /// Transfer sequence retained for browser diagnostics.
    #[cfg(target_arch = "wasm32")]
    transfer: u64,
    /// Metadata byte count reported in surface traces.
    #[cfg(target_arch = "wasm32")]
    bytes: usize,
    /// Optional metadata fingerprint computed for diagnostic comparison.
    #[cfg(target_arch = "wasm32")]
    fingerprint: Option<u64>,
}

impl Image {
    /// Test whether a cutoff covers this product or the input of its derived output.
    fn withdrawn(&self, cutoff: super::Withdrawal) -> bool {
        cutoff.covers(&self.product)
            || self
                .pending
                .content
                .metadata::<generated::UpscaleImageMetadata>()
                .is_some_and(|output| cutoff.covers(&output.input))
    }
}

/// Small logical identities retained independently of the physical sample lifetime.
struct Selection {
    /// Selected frame for a presentation source kind.
    product: generated::VisualFrame,
    /// Underlying frame when the selection is a derived product.
    input: Option<generated::VisualFrame>,
    /// Accepted publication providing the product directly.
    direct: Option<FrameReady>,
    /// Publication also carrying this product as its input.
    embedded: Option<FrameReady>,
    /// Dataset identity and Explore mode captured with the selection.
    explore: Option<(u64, generated::ExploreMode)>,
}

thread_local! {
    //// Per-thread selection slots indexed by native presentation source kind.
    static SELECTED: RefCell<[Option<Selection>; generated::PRESENTATION_SOURCE_KIND_VALUES.len()]> =
        const { RefCell::new([const { None }; generated::PRESENTATION_SOURCE_KIND_VALUES.len()]) };
    //// Thread-local set of installed images awaiting retirement or withdrawal.
    static IMAGES: RefCell<Vec<Image>> = RefCell::new(Vec::with_capacity(super::SAMPLE_CAPACITY));
}

/// Require nonzero source instance and frame revision with nonempty content contained in the frame
/// extent.
pub(super) fn valid_content(frame: &generated::VisualFrame) -> bool {
    frame.source.instance != 0 && frame.revision != 0 && valid_region(&frame.content, &frame.extent)
}

/// Require nonempty dimensions and checked right and bottom edges within the image.
pub(crate) fn valid_region(
    region: &generated::VisualRegion,
    extent: &generated::VisualExtent,
) -> bool {
    region.width != 0
        && region.height != 0
        && region
            .x
            .checked_add(region.width)
            .is_some_and(|end| end <= extent.width)
        && region
            .y
            .checked_add(region.height)
            .is_some_and(|end| end <= extent.height)
}

/// Check that a Detail publication identifies a dataset and selected image with valid content.
fn valid_detail(source: &generated::ExploreImageMetadata) -> bool {
    source.mode == generated::ExploreMode::Detail
        && source.dataset.identity != 0
        && source.selectedimage.is_some()
        && valid_content(&source.frame)
}

/// Validate available sample geometry and exact agreement between selected detail and frame.
fn valid_validation(snapshot: &generated::ValidationImageMetadata) -> bool {
    snapshot.contentidentity != 0
        && valid_content(&snapshot.frame)
        && snapshot.detail == snapshot.selected.is_some()
        && (!snapshot.detail
            || snapshot.samples.iter().any(|sample| {
                sample.available
                    && Some(&sample.identity) == snapshot.selected.as_ref()
                    && snapshot.frame.extent == sample.pixelextent
                    && snapshot.frame.content == sample.content
                    && snapshot.frame.sourceextent == sample.sourceextent
            }))
        && snapshot.samples.iter().all(|sample| {
            !sample.available
                || (sample.identity.generation != 0
                    && sample.pixelextent.width != 0
                    && sample.pixelextent.height != 0
                    && valid_region(&sample.content, &sample.pixelextent)
                    && ((snapshot.detail && Some(&sample.identity) != snapshot.selected.as_ref())
                        || valid_region(&sample.crop, &snapshot.frame.extent)))
        })
}

/// Borrow uninitialized bytes for one synchronous metadata copy. Return none on excessive length or
/// allocation failure. Consume the initialized slice before the listener accepts another offer.
#[cfg(any(target_arch = "wasm32", test))]
pub(super) fn receive_storage(
    bytes: &mut Vec<u8>,
    length: usize,
) -> Option<&mut [std::mem::MaybeUninit<u8>]> {
    let limit = generated::GRAPHICS_METADATA_BYTE_CAPACITY;
    if length > limit {
        return None;
    }
    bytes.clear();
    if length > bytes.capacity() {
        let headroom = bytes.capacity().saturating_mul(2).min(limit);
        if headroom <= length || bytes.try_reserve_exact(headroom).is_err() {
            bytes.try_reserve_exact(length).ok()?;
        }
    }
    Some(&mut bytes.spare_capacity_mut()[..length])
}

/// Validate the graphics envelope and typed product before installing an image paired to the exact
/// receipt.
pub(crate) fn install(
    frame: FrameReady,
    width: u32,
    height: u32,
    transfer: u64,
    bytes: &[u8],
) -> Result<(), String> {
    if bytes.len() > generated::GRAPHICS_METADATA_BYTE_CAPACITY {
        return Err("graphics metadata envelope overflow".into());
    }
    let (sampling, bytes) = SourceSampling::decode(
        bytes,
        frame.content_width,
        frame.content_height,
        frame.texture_claim(),
        (frame.high, frame.low),
        transfer,
    )
    .ok_or_else(|| "invalid graphics source range".to_string())?;
    if bytes.len() > generated::WORKSPACE_METADATA_BYTE_CAPACITY {
        return Err("graphics application payload overflow".into());
    }
    if sampling.is_some() && !frame.direct_sampling {
        return Err("typed sample requires direct graphics ownership".into());
    }
    if transfer == 0 || width < frame.content_width || height < frame.content_height {
        return Err("invalid graphics image capacity".into());
    }
    #[cfg(target_arch = "wasm32")]
    let decode_started = super::renderer::surface_trace_enabled().then(iced::time::Instant::now);
    let value = crate::protocol::cbor::decode_graphics_value(
        bytes,
        generated::WORKSPACE_METADATA_BYTE_CAPACITY,
    )
    .map_err(|error| error.0)?;
    #[cfg(target_arch = "wasm32")]
    let decode_observation = decode_started.map(|start| {
        let decode_ns = start.elapsed().as_nanos();
        let allocations = crate::protocol::cbor::graphics_value_allocations(&value);
        (decode_ns, allocations, iced::time::Instant::now())
    });
    let metadata = generated::WorkspaceImageMetadata::from_application_transport_value(value)?;
    if metadata.schemafingerprint != generated::SCHEMA_FINGERPRINT
        || !frame.matches_content(&metadata.frame)
    {
        return Err("graphics image metadata identity mismatch".into());
    }
    let product = generated::decode_workspace_image_product(
        metadata.product.systemid,
        metadata.product.value,
    )?;
    let source = metadata
        .source
        .map(|source| generated::decode_workspace_image_product(source.systemid, source.value))
        .transpose()?;
    #[cfg(target_arch = "wasm32")]
    if let Some((decode_ns, allocations, start)) = decode_observation {
        let projection_ns = start.elapsed().as_nanos();
        super::renderer::emit_surface_trace(&format!(
            r#"{{"event":"iced.frame.metadata_decode","metadata_bytes":{},"value_decode_ns":{decode_ns},"value_allocations":{allocations},"typed_projection_ns":{projection_ns}{}}}"#,
            bytes.len(),
            super::renderer::frame_trace_fields(Some(frame))
        ));
    }
    if source.is_some() && !matches!(&product, WorkspaceImageProduct::Upscale(_)) {
        return Err("unexpected graphics source metadata".into());
    }
    let prepared = match &product {
        WorkspaceImageProduct::Explore(snapshot) if snapshot.frame == metadata.frame => {
            if snapshot.mode == generated::ExploreMode::Gallery {
                if !super::gallery::valid_layout(snapshot) {
                    return Err("invalid graphics atlas metadata".into());
                }
            } else if !valid_detail(snapshot) {
                return Err("invalid graphics detail metadata".into());
            }
            if snapshot.mode == generated::ExploreMode::Gallery {
                Prepared::Gallery(Arc::new(super::labels::GalleryContent::new(
                    snapshot.clone(),
                )))
            } else {
                Prepared::Detail(DetailContent::new(snapshot.clone(), None))
            }
        }
        WorkspaceImageProduct::Annotation(snapshot) if snapshot.frame == metadata.frame => {
            Prepared::None
        }
        WorkspaceImageProduct::Upscale(snapshot) if snapshot.frame == metadata.frame => {
            if !valid_content(&snapshot.frame)
                || snapshot.frame.sourceextent != snapshot.input.sourceextent
                || !valid_content(&snapshot.input)
                || snapshot.preparedextent.width < snapshot.input.extent.width
                || snapshot.preparedextent.height < snapshot.input.extent.height
                || !valid_region(&snapshot.preparedcontent, &snapshot.preparedextent)
                || snapshot
                    .preparedextent
                    .checked_scale(generated::UpscaleImageMetadata::OUTPUT_SCALE)
                    .as_ref()
                    != Some(&snapshot.frame.extent)
                || snapshot
                    .preparedcontent
                    .checked_scale(generated::UpscaleImageMetadata::OUTPUT_SCALE)
                    .as_ref()
                    != Some(&snapshot.frame.content)
            {
                return Err("invalid derived image geometry".into());
            }
            match &source {
                Some(WorkspaceImageProduct::Explore(source))
                    if source.frame == snapshot.input && valid_detail(source) =>
                {
                    Prepared::Detail(DetailContent::new(source.clone(), Some(snapshot.clone())))
                }
                Some(WorkspaceImageProduct::Validation(source))
                    if source.frame == snapshot.input
                        && source.detail
                        && valid_validation(source) =>
                {
                    Prepared::Validation(Arc::new(
                        super::labels::ValidationContent::new(source.clone())
                            .with_upscale(snapshot.clone()),
                    ))
                }
                Some(WorkspaceImageProduct::Predict(source))
                    if source.frame == snapshot.input && source.contentidentity != 0 =>
                {
                    Prepared::Prediction(Arc::new(
                        super::labels::PredictionContent::new(source.clone())
                            .with_upscale(snapshot.clone()),
                    ))
                }
                Some(WorkspaceImageProduct::Live(source))
                    if source.frame == snapshot.input && !source.capture.preview =>
                {
                    Prepared::Prediction(Arc::new(
                        super::labels::PredictionContent::from_live(source.clone())
                            .with_upscale(snapshot.clone()),
                    ))
                }
                _ => return Err("graphics detail source identity mismatch".into()),
            }
        }
        WorkspaceImageProduct::Predict(snapshot)
            if snapshot.frame == metadata.frame
                && snapshot.contentidentity != 0
                && valid_content(&snapshot.frame) =>
        {
            Prepared::Prediction(Arc::new(super::labels::PredictionContent::new(
                snapshot.clone(),
            )))
        }
        WorkspaceImageProduct::Validation(snapshot)
            if snapshot.frame == metadata.frame && snapshot.contentidentity != 0 =>
        {
            if !valid_validation(snapshot) {
                return Err("invalid validation sample image geometry".into());
            }
            Prepared::Validation(Arc::new(super::labels::ValidationContent::new(
                snapshot.clone(),
            )))
        }
        WorkspaceImageProduct::Live(snapshot)
            if snapshot.frame == metadata.frame
                && valid_content(&snapshot.frame)
                && (!snapshot.capture.preview
                    || (snapshot.capture.sampled.x == 0
                        && snapshot.capture.sampled.y == 0
                        && snapshot.capture.sampled.width
                            == snapshot.capture.sourceextent.width
                        && snapshot.capture.sampled.height
                            == snapshot.capture.sourceextent.height
                        && valid_region(
                            &snapshot.capture.sampled,
                            &snapshot.capture.sourceextent,
                        ))) =>
        {
            Prepared::Prediction(Arc::new(super::labels::PredictionContent::from_live(
                snapshot.clone(),
            )))
        }
        _ => return Err("graphics metadata does not describe this visual product".into()),
    };
    let content = Content {
        product: Some(product),
        source,
        prepared,
    };
    let surface = Surface {
        high: frame.high,
        low: frame.low,
        width,
        height,
        frame: Some(frame),
        crop: None,
        display_extent: None,
        viewer_identity: content
            .prediction()
            .map(|content| content.identity())
            .or_else(|| {
                content.validation().map(|content| {
                    (
                        generated::presentation_source_session(
                            generated::PresentationSourceKind::Validation,
                        ),
                        content.metadata.contentidentity,
                    )
                })
            })
            .or_else(|| {
                content
                    .detail()?
                    .viewer_identity()
                    .map(|(dataset, image)| (dataset, u64::from(image)))
            }),
        fit_revision: 0,
    };
    let placement = content.gallery().map_or(Placement::Contain, |snapshot| {
        super::gallery::placement(&snapshot.metadata)
    });
    let image = Image {
        frame,
        sampling,
        buffers: Default::default(),
        product: metadata.frame,
        pending: PendingImage {
            read: None,
            surface,
            content,
            placement,
            complete: super::copy_completed(frame),
            view_ready: true,
        },
        #[cfg(target_arch = "wasm32")]
        transfer,
        #[cfg(target_arch = "wasm32")]
        bytes: bytes.len(),
        #[cfg(target_arch = "wasm32")]
        fingerprint: super::surface_trace_enabled().then(|| fingerprint(bytes)),
    };
    IMAGES.with(|images| {
        let mut images = images.borrow_mut();
        if images.iter().any(|image| image.frame == frame) {
            return Err("duplicate graphics image metadata".into());
        }
        if images.len() == super::SAMPLE_CAPACITY {
            return Err("graphics metadata custody capacity exhausted".into());
        }
        if let Some(gallery) = image.pending.content.gallery().map(Arc::as_ref) {
            super::trace_gallery_source(&gallery.metadata);
        }
        images.push(image);
        Ok(())
    })
}

/// Compute a 64-bit FNV-1a fingerprint for metadata diagnostics.
#[cfg(target_arch = "wasm32")]
fn fingerprint(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf29ce484222325_u64, |hash, byte| {
        (hash ^ u64::from(*byte)).wrapping_mul(0x100000001b3)
    })
}

impl Content {
    /// Borrow typed metadata from the displayed product or its embedded source.
    fn metadata<T: generated::WorkspaceProductMetadata>(&self) -> Option<&Arc<T>> {
        self.product
            .as_ref()
            .and_then(T::from_product)
            .or_else(|| self.source.as_ref().and_then(T::from_product))
    }
}

/// Install the selection only after the controller has accepted its physical publication.
pub(crate) fn select(frame: FrameReady) {
    IMAGES.with_borrow(|images| {
        let Some(image) = images.iter().find(|image| image.frame == frame) else {
            return;
        };
        let content = &image.pending.content;
        let explore = content
            .metadata::<generated::ExploreImageMetadata>()
            .map(|image| (image.dataset.identity, image.mode));
        SELECTED.with_borrow_mut(|selected| {
            let mut choose = |product: &generated::VisualFrame,
                              direct: bool,
                              input: Option<&generated::VisualFrame>| {
                let slot = &mut selected[product.source.kind as usize];
                if let Some(prior) = slot {
                    if !direct && prior.direct.is_some() && prior.product != *product {
                        return;
                    }
                    if prior.product == *product {
                        if direct {
                            prior.direct = Some(frame);
                            prior.input = input.cloned();
                        } else {
                            prior.embedded = Some(frame);
                        }
                        if direct || prior.direct.is_none() {
                            prior.explore = explore;
                        }
                        return;
                    }
                }
                *slot = Some(Selection {
                    product: product.clone(),
                    input: input.cloned(),
                    direct: direct.then_some(frame),
                    embedded: (!direct).then_some(frame),
                    explore,
                });
            };
            let input = content
                .metadata::<generated::UpscaleImageMetadata>()
                .map(|derived| &derived.input);
            choose(&image.product, true, input);
            if let Some(input) = input {
                choose(input, false, None);
            }
        });
    });
}

/// Check a requested upscale against its kernel, input and document. Without a request, reject only
/// a conflict with a direct input selection.
pub(crate) fn admits_derived(
    frame: FrameReady,
    output: &generated::UpscaleImageMetadata,
    request: Option<&generated::UpscaleRequest>,
) -> bool {
    if let Some(request) = request {
        // A viewer can request the still-drawn input after the direct producer selected its successor.
        return request.kernel == output.kernel
            && request.source == output.input
            && IMAGES.with_borrow(|images| {
                images
                    .iter()
                    .find(|image| image.frame == frame)
                    .and_then(|image| image.pending.content.viewer_source())
                    .is_some_and(|(_, document)| *document == request.document)
            });
    }
    SELECTED.with_borrow(|selected| {
        selected[output.input.source.kind as usize]
            .as_ref()
            .is_none_or(|prior| prior.direct.is_none() || prior.product == output.input)
    })
}

/// Read selected Explore dataset, mode and logical frame together.
pub(crate) fn explore_selection() -> Option<(u64, generated::ExploreMode, generated::VisualFrame)> {
    SELECTED.with_borrow(|selected| {
        let selection = selected[generated::PresentationSourceKind::Explore as usize].as_ref()?;
        let (dataset, mode) = selection.explore?;
        Some((dataset, mode, selection.product.clone()))
    })
}

/// Return Explore metadata only for the owning publication, giving direct selection priority.
pub(crate) fn selected_explore_publication(
    frame: FrameReady,
) -> Option<(generated::VisualFrame, Arc<generated::ExploreImageMetadata>)> {
    let owner = SELECTED.with_borrow(|selected| {
        let selection = selected[generated::PresentationSourceKind::Explore as usize].as_ref()?;
        selection.direct.or(selection.embedded)
    });
    // A direct receipt owns its mapping even after its physical read retires.
    if owner != Some(frame) {
        return None;
    }
    IMAGES.with_borrow(|images| {
        let image = images.iter().find(|image| image.frame == frame)?;
        Some((
            image.product.clone(),
            image
                .pending
                .content
                .metadata::<generated::ExploreImageMetadata>()?
                .clone(),
        ))
    })
}

/// The last accepted direct selection owns its source. A derived publication can
/// supply that same input after the direct slot retires, or establish its own input.
pub(crate) fn offered<T: generated::WorkspaceProductMetadata>() -> Option<Arc<T>> {
    SELECTED.with_borrow(|selected| selected[T::KIND as usize].as_ref()?.metadata())
}

/// Find metadata for this exact input, including a retained pairing from the selected upscale.
pub(crate) fn offered_for<T: generated::WorkspaceProductMetadata>(
    input: &generated::VisualFrame,
) -> Option<Arc<T>> {
    SELECTED.with_borrow(|selected| {
        if input.source.kind != T::KIND {
            return None;
        }
        let current = selected[T::KIND as usize].as_ref();
        if let Some(exact) = current
            .filter(|choice| choice.product == *input)
            .and_then(Selection::metadata::<T>)
        {
            return Some(exact);
        }
        // A completed method can still own this request's input after the
        // direct source selected another product. Only the selected method's
        // exact physical pair may answer that lifecycle inquiry.
        let output = selected[generated::PresentationSourceKind::Upscale as usize].as_ref()?;
        if output.input.as_ref() != Some(input) {
            return None;
        }
        paired::<T>(output.direct?)
    })
}

impl Selection {
    /// Prefer the direct publication's metadata and fall back to the embedded pairing.
    fn metadata<T: generated::WorkspaceProductMetadata>(&self) -> Option<Arc<T>> {
        self.direct
            .and_then(paired::<T>)
            .or_else(|| self.embedded.and_then(paired::<T>))
    }
}

/// Check an installed frame and its possible input against the withdrawal cutoff.
pub(super) fn withdrawn(frame: FrameReady, cutoff: super::Withdrawal) -> bool {
    IMAGES.with_borrow(|images| {
        images
            .iter()
            .find(|image| image.frame == frame)
            .is_some_and(|image| image.withdrawn(cutoff))
    })
}

/// Clone the requested typed metadata only from the matching physical offer.
pub(crate) fn paired<T: generated::WorkspaceProductMetadata>(frame: FrameReady) -> Option<Arc<T>> {
    IMAGES.with_borrow(|images| {
        images
            .iter()
            .find(|image| image.frame == frame)?
            .pending
            .content
            .metadata::<T>()
            .cloned()
    })
}

/// Look up surface geometry for the exact installed publication.
pub(crate) fn surface(frame: FrameReady) -> Option<Surface> {
    IMAGES.with(|images| {
        images
            .borrow()
            .iter()
            .find(|image| image.frame == frame)
            .map(|image| image.pending.surface)
    })
}

/// Return the typed sampling layout when the matching offer supplies one.
pub(super) fn sampling(frame: FrameReady) -> Option<SourceSampling> {
    IMAGES.with_borrow(|images| images.iter().find(|image| image.frame == frame)?.sampling)
}

/// Initialize one shared buffer claim per occupied publication across widgets and shader
/// reconstruction.
pub(super) fn linear_binding(
    frame: FrameReady,
    create: impl FnOnce(SourceSampling) -> LinearBinding,
) -> Option<LinearBinding> {
    IMAGES.with_borrow(|images| {
        let image = images.iter().find(|image| image.frame == frame)?;
        let sampling = image.sampling?;
        Some(image.buffers.get_or_init(|| create(sampling)).clone())
    })
}
/// Clone the pending sample data for an installed frame.
pub(super) fn pending(frame: FrameReady) -> Option<PendingImage> {
    IMAGES.with(|images| {
        images
            .borrow()
            .iter()
            .find(|image| image.frame == frame)
            .map(|image| image.pending.clone())
    })
}

/// Share the prepared object labels for the indicated physical offer.
pub(super) fn prediction(frame: FrameReady) -> Option<Arc<super::labels::PredictionContent>> {
    IMAGES.with(|images| {
        let images = images.borrow();
        let image = images.iter().find(|image| image.frame == frame)?;
        image.pending.content.prediction().cloned()
    })
}

/// Clone the logical frame corresponding to a physical receipt.
pub(crate) fn product(frame: FrameReady) -> Option<generated::VisualFrame> {
    IMAGES.with(|images| {
        images
            .borrow()
            .iter()
            .find(|image| image.frame == frame)
            .map(|image| image.product.clone())
    })
}

/// Format transfer details only when the matching image retained a fingerprint.
#[cfg(target_arch = "wasm32")]
pub(super) fn trace_fields(frame: FrameReady) -> String {
    IMAGES.with(|images| images.borrow().iter().find(|image| image.frame == frame)
        .and_then(|image| image.fingerprint.map(|fingerprint|
            format!(",\"transfer_sequence\":{},\"metadata_bytes\":{},\"metadata_fingerprint\":\"{fingerprint:016x}\"",
                image.transfer, image.bytes))).unwrap_or_default())
}

/// Remove covered selections and offers including outputs derived from withdrawn inputs.
pub(super) fn withdraw(withdrawal: super::Withdrawal) {
    SELECTED.with_borrow_mut(|selected| {
        for slot in selected {
            if slot.as_ref().is_some_and(|choice| {
                withdrawal.covers(&choice.product)
                    || choice
                        .input
                        .as_ref()
                        .is_some_and(|input| withdrawal.covers(input))
            }) {
                *slot = None;
            }
        }
    });
    IMAGES.with_borrow_mut(|images| images.retain(|image| !image.withdrawn(withdrawal)));
}

/// Clear old selections and release offers while outstanding encoder reads retain their own
/// lifetimes.
#[cfg(any(target_arch = "wasm32", test))]
pub(crate) fn binding_changed() {
    SELECTED.with_borrow_mut(|selected| selected.fill_with(|| None));
    // No future publication may claim an old-binding offer. Encoder tokens retain
    // their own physical release even once the metadata has left this owner.
    let images = IMAGES.with_borrow_mut(std::mem::take);
    for image in images {
        super::release(image.frame);
    }
}

/// Check whether any installed metadata still names the specified arena.
pub(super) fn has_arena(arena: (u64, u64)) -> bool {
    IMAGES.with_borrow(|images| {
        images
            .iter()
            .any(|image| (image.frame.high, image.frame.low) == arena)
    })
}

/// Remove unread arena offers before dispatching releases that may reenter metadata handling.
pub(super) fn release_unacquired(arena: (u64, u64)) {
    // Release dispatch may synchronously retire metadata or settle another read.
    let mut frames = Vec::new();
    IMAGES.with_borrow_mut(|images| {
        images.retain(|image| {
            let frame = image.frame;
            if (frame.high, frame.low) != arena || super::has_live_read(frame) {
                return true;
            }
            frames.push(frame);
            false
        })
    });
    for frame in frames {
        super::release(frame);
    }
}

/// Forget the exact physical offer while leaving logical selection state intact.
pub(crate) fn retire(frame: FrameReady) {
    IMAGES.with(|images| images.borrow_mut().retain(|image| image.frame != frame));
}

#[cfg(test)]
pub(crate) fn reset() {
    IMAGES.with(|images| images.borrow_mut().clear());
    SELECTED.with_borrow_mut(|selected| selected.fill_with(|| None));
}

#[cfg(test)]
pub(crate) fn encode_product<T: crate::application_codec::IntoApplicationValue>(
    system: generated::ApplicationSystem,
    product: T,
) -> generated::SystemSnapshot {
    generated::SystemSnapshot {
        systemid: generated::application_system_stable_id(system),
        value: product.into_application_transport_value(),
    }
}

#[cfg(test)]
pub(crate) fn encode(
    frame: generated::VisualFrame,
    product: generated::SystemSnapshot,
    source: Option<generated::SystemSnapshot>,
) -> Vec<u8> {
    use crate::application_codec::IntoApplicationValue;
    let metadata = generated::WorkspaceImageMetadata {
        schemafingerprint: generated::SCHEMA_FINGERPRINT,
        frame,
        product,
        source,
    };
    let mut bytes = Vec::new();
    crate::protocol::cbor::encode_value(&metadata.into_application_transport_value(), &mut bytes)
        .unwrap();
    bytes
}

#[cfg(test)]
pub(crate) fn install_explore(frame: FrameReady, snapshot: &generated::ExploreImageMetadata) {
    retire(frame);
    install(
        frame,
        frame.content_width,
        frame.content_height,
        frame.presentation_revision,
        &encode(
            snapshot.frame.clone(),
            encode_product(generated::ApplicationSystem::Explore, snapshot.clone()),
            None,
        ),
    )
    .unwrap();
    select(frame);
}

#[cfg(test)]
mod tests {
    use super::super::{assert_releases, reset_test_releases};
    use super::*;
    #[test]
    fn graphics_receive_storage_reuses_exact_slices_and_keeps_listeners_independent() {
        let mut active = Vec::new();
        let mut other = Vec::new();
        let first = receive_storage(&mut active, 512).unwrap();
        assert_eq!(first.len(), 512);
        let pointer = first.as_ptr();
        assert_eq!(active.capacity(), 512);
        let concurrent = receive_storage(&mut other, 512).unwrap();
        let other_pointer = concurrent.as_ptr();
        assert_ne!(other_pointer, pointer);
        for size in [8, 511, 0, 512] {
            let storage = receive_storage(&mut active, size).unwrap();
            assert_eq!(storage.as_ptr(), pointer);
            assert_eq!(storage.len(), size);
        }
        let mut growths = 0;
        for size in 513..=4096 {
            growths += usize::from(size > active.capacity());
            assert_eq!(receive_storage(&mut active, size).unwrap().len(), size);
        }
        assert_eq!(growths, 3);
        let limit = generated::GRAPHICS_METADATA_BYTE_CAPACITY;
        let large = limit / 2 + 1;
        assert_eq!(receive_storage(&mut active, large).unwrap().len(), large);
        assert_eq!(
            receive_storage(&mut active, large + 1).unwrap().len(),
            large + 1
        );
        assert_eq!(active.capacity(), limit);
        let full = receive_storage(&mut active, limit).unwrap();
        assert_eq!(full.len(), limit);
        let full_pointer = full.as_ptr();
        assert!(receive_storage(&mut active, limit + 1).is_none());
        assert_eq!(
            receive_storage(&mut active, 512).unwrap().as_ptr(),
            full_pointer
        );
        assert_eq!(
            receive_storage(&mut other, 512).unwrap().as_ptr(),
            other_pointer
        );
        use crate::application_codec::Value;
        let projected = Value::Object(vec![(
            "key".into(),
            Value::Array(vec![
                Value::Text("value".into()),
                Value::Bytes(vec![1; 8]),
                Value::Null,
            ]),
        )]);
        assert_eq!(
            crate::protocol::cbor::graphics_value_allocations(&projected),
            5
        );
    }

    #[test]
    fn generated_pixel_geometry_scaling_checks_each_member() {
        let scale = generated::UpscaleImageMetadata::OUTPUT_SCALE;
        assert_eq!(scale, 4);
        let region = generated::VisualRegion {
            x: 2,
            y: 3,
            width: 5,
            height: 7,
        };
        assert_eq!(
            region.checked_scale(scale),
            Some(generated::VisualRegion {
                x: 8,
                y: 12,
                width: 20,
                height: 28,
            })
        );
        assert_eq!(
            region.checked_scale(0),
            Some(generated::VisualRegion {
                x: 0,
                y: 0,
                width: 0,
                height: 0
            })
        );
        let limit = u32::MAX / scale;
        assert_eq!(
            generated::VisualExtent {
                width: limit,
                height: limit
            }
            .checked_scale(scale),
            Some(generated::VisualExtent {
                width: limit * scale,
                height: limit * scale
            })
        );
        for member in 0..6 {
            let mut extent = generated::VisualExtent {
                width: 1,
                height: 1,
            };
            let mut region = generated::VisualRegion {
                x: 1,
                y: 1,
                width: 1,
                height: 1,
            };
            match member {
                0 => extent.width = limit + 1,
                1 => extent.height = limit + 1,
                2 => region.x = limit + 1,
                3 => region.y = limit + 1,
                4 => region.width = limit + 1,
                _ => region.height = limit + 1,
            }
            assert_eq!(extent.checked_scale(scale).is_none(), member < 2);
            assert_eq!(region.checked_scale(scale).is_none(), member >= 2);
        }
    }

    #[test]
    fn paired_geometry_accepts_missing_source_and_rejects_inconsistent_samples() {
        let (_model, _) = crate::view_model::test_support::explore_presentation();
        let mut detail = crate::view_model::test_support::offered_explore();
        for region in [
            generated::VisualRegion {
                x: 0,
                y: 0,
                width: 640,
                height: 480,
            },
            generated::VisualRegion {
                x: 0,
                y: 80,
                width: 640,
                height: 320,
            },
        ] {
            detail.frame.content = region;
            assert!(valid_detail(&detail));
            for (width, height) in [(0, 480), (640, 0)] {
                let mut fallback = detail.clone();
                fallback.frame.sourceextent = generated::VisualExtent { width, height };
                assert!(valid_detail(&fallback));
            }
        }
        let mut image = crate::view_model::test_support::validation_image_metadata();
        for region in [
            generated::VisualRegion {
                x: 0,
                y: 0,
                width: 200,
                height: 200,
            },
            generated::VisualRegion {
                x: 0,
                y: 50,
                width: 200,
                height: 100,
            },
        ] {
            image.detail = true;
            image.selected = Some(image.samples[0].identity.clone());
            image.samples[0].content = region.clone();
            image.frame.content = region;
            image.frame.extent = image.samples[0].pixelextent.clone();
            image.frame.sourceextent = image.samples[0].sourceextent.clone();
            image.samples[0].crop = generated::VisualRegion {
                x: 0,
                y: 0,
                width: 200,
                height: 200,
            };
            assert!(valid_validation(&image));
            for invalid in 0..5 {
                let mut changed = image.clone();
                match invalid {
                    0 => changed.frame.sourceextent.width = 0,
                    1 => changed.samples[0].sourceextent.height += 1,
                    2 => changed.samples[0].content.x = u32::MAX,
                    3 => changed.samples[0].content.height += 1,
                    _ => changed.samples[1].content.width = 201,
                }
                assert!(!valid_validation(&changed));
            }
        }
    }

    #[test]
    fn validation_geometry_requires_the_selected_retained_sample() {
        let mut image = crate::view_model::test_support::validation_image_metadata();
        assert!(valid_validation(&image));
        image.samples[1].crop.x = u32::MAX;
        assert!(!valid_validation(&image));
        image.samples[1].available = false;
        assert!(valid_validation(&image));
        image.samples[1].available = true;
        image.detail = true;
        assert!(!valid_validation(&image));
        image.selected = Some(image.samples[0].identity.clone());
        image.frame.extent = image.samples[0].pixelextent.clone();
        image.frame.content = image.samples[0].content.clone();
        image.frame.sourceextent = image.samples[0].sourceextent.clone();
        image.samples[0].crop = image.frame.content.clone();
        image.samples[1].crop = generated::VisualRegion {
            x: 0,
            y: 0,
            width: 0,
            height: 0,
        };
        assert!(valid_validation(&image));
        image.samples[0].available = false;
        assert!(!valid_validation(&image));
        image.samples[0].available = true;
        image.samples[0].crop.width = image.frame.extent.width + 1;
        assert!(!valid_validation(&image));
    }

    #[test]
    fn validation_rejects_empty_and_outside_content_and_pairs_derived_identity() {
        let original = crate::view_model::test_support::validation_image_metadata();
        for content in [
            generated::VisualRegion {
                x: 0,
                y: 0,
                width: 0,
                height: 576,
            },
            generated::VisualRegion {
                x: 1,
                y: 0,
                width: 512,
                height: 576,
            },
            generated::VisualRegion {
                x: u32::MAX,
                y: 0,
                width: 2,
                height: 576,
            },
        ] {
            let mut invalid = original.clone();
            invalid.frame.content = content;
            assert!(!valid_validation(&invalid));
        }
        let mut source = original;
        source.detail = true;
        source.selected = Some(source.samples[0].identity.clone());
        source.frame.extent = source.samples[0].pixelextent.clone();
        source.frame.sourceextent = source.samples[0].sourceextent.clone();
        source.frame.resizemode = Some(generated::ImageResizeMode::Stretch);
        source.frame.content = generated::VisualRegion {
            x: 0,
            y: 0,
            width: 200,
            height: 200,
        };
        source.samples[0].crop = source.frame.content.clone();
        assert!(valid_validation(&source));
        let mut derived_frame = source.frame.clone();
        derived_frame.source.kind = generated::PresentationSourceKind::Upscale;
        derived_frame.resizemode = None;
        derived_frame.extent = generated::VisualExtent {
            width: 1600,
            height: 800,
        };
        derived_frame.content = generated::VisualRegion {
            x: 0,
            y: 0,
            width: 1600,
            height: 800,
        };
        let physical = crate::view_model::test_support::physical_frame(
            generated::presentation_source_session(generated::PresentationSourceKind::Upscale),
            derived_frame.revision,
            1,
            1600,
            800,
        );
        let derived = generated::UpscaleImageMetadata {
            kernel: crate::generated::UpscaleKernel::Default,
            frame: derived_frame.clone(),
            preparedextent: generated::VisualExtent {
                width: 400,
                height: 200,
            },
            preparedcontent: generated::VisualRegion {
                x: 0,
                y: 0,
                width: 400,
                height: 200,
            },
            input: source.frame.clone(),
            scene: generated::fixture_exploreimagemetadata().unwrap().scene,
        };
        let bytes = encode(
            derived_frame.clone(),
            encode_product(generated::ApplicationSystem::Upscale, derived.clone()),
            Some(encode_product(
                generated::ApplicationSystem::Validation,
                source.clone(),
            )),
        );
        reset_test_releases();
        install(physical, 1600, 800, 1, &bytes).unwrap();
        assert!(offered::<generated::ValidationImageMetadata>().is_none());
        select(physical);
        assert_eq!(
            offered::<generated::ValidationImageMetadata>()
                .unwrap()
                .frame,
            source.frame
        );
        let missing = encode(
            derived_frame.clone(),
            encode_product(generated::ApplicationSystem::Upscale, derived.clone()),
            None,
        );
        let later = FrameReady {
            presentation_revision: physical.presentation_revision + 1,
            ..physical
        };
        assert!(install(later, 1600, 800, 2, &missing).is_err());
        assert!(pending(later).is_none());
        assert!(pending(physical).is_some());
        assert_eq!(
            offered::<generated::ValidationImageMetadata>()
                .unwrap()
                .frame,
            source.frame
        );
        for wrong_outer in [false, true] {
            let mut incoming = derived.clone();
            let mut nested = source.clone();
            if wrong_outer {
                incoming.frame.source.instance += 1;
            } else {
                nested.frame.source.instance += 1;
                incoming.input = nested.frame.clone();
            }
            let malformed = encode(
                incoming.frame.clone(),
                encode_product(generated::ApplicationSystem::Upscale, incoming),
                Some(encode_product(
                    generated::ApplicationSystem::Validation,
                    nested,
                )),
            );
            let later = FrameReady {
                presentation_revision: physical.presentation_revision + 1,
                ..physical
            };
            assert_eq!(
                install(later, 1600, 800, 2, &malformed).unwrap_err(),
                "workspace image product source mismatch"
            );
            assert_eq!(
                offered::<generated::UpscaleImageMetadata>().unwrap().frame,
                derived_frame
            );
            assert_eq!(
                offered::<generated::ValidationImageMetadata>()
                    .unwrap()
                    .frame,
                source.frame
            );
        }
        let mut next = source.clone();
        next.frame.revision += 1;
        let next_offer = crate::view_model::test_support::product_surface(
            &next.frame,
            encode_product(generated::ApplicationSystem::Validation, next.clone()),
            None,
            2,
        )
        .frame
        .unwrap();
        let later_derived_offer = FrameReady {
            presentation_revision: next_offer.presentation_revision + 1,
            ..physical
        };
        install(later_derived_offer, 1600, 800, 3, &bytes).unwrap();
        select(later_derived_offer);
        assert_eq!(
            paired::<generated::ValidationImageMetadata>(later_derived_offer)
                .unwrap()
                .frame,
            source.frame
        );
        assert_eq!(
            offered::<generated::ValidationImageMetadata>()
                .unwrap()
                .frame,
            next.frame
        );
        retire(next_offer);
        assert!(offered::<generated::ValidationImageMetadata>().is_none());
        assert_eq!(
            offered_for::<generated::ValidationImageMetadata>(&source.frame)
                .unwrap()
                .frame,
            source.frame
        );
        assert_eq!(
            paired::<generated::ValidationImageMetadata>(later_derived_offer)
                .unwrap()
                .frame,
            source.frame
        );
        retire(later_derived_offer);
        retire(physical);
        for invalid in 0..5 {
            let mut changed = derived.clone();
            match invalid {
                0 => changed.frame.sourceextent.width = 0,
                1 => changed.frame.sourceextent.height += 1,
                2 => changed.frame.content.width -= 1,
                3 => changed.frame.content.x += 1,
                _ => changed.input.extent.width = u32::MAX,
            }
            let bytes = encode(
                changed.frame.clone(),
                encode_product(generated::ApplicationSystem::Upscale, changed),
                Some(encode_product(
                    generated::ApplicationSystem::Validation,
                    source.clone(),
                )),
            );
            assert!(install(physical, 1600, 800, 2, &bytes).is_err());
            assert!(pending(physical).is_none());
        }
        source.frame.revision += 1;
        let invalid = encode(
            derived_frame,
            encode_product(generated::ApplicationSystem::Upscale, derived),
            Some(encode_product(
                generated::ApplicationSystem::Validation,
                source,
            )),
        );
        assert!(install(physical, 1600, 800, 2, &invalid).is_err());
        reset_test_releases();
    }

    #[test]
    fn explore_preparation_is_shared_by_pending_and_completed_publications() {
        for referenced in [false, true] {
            reset_test_releases();
            let (model, frame) = crate::view_model::test_support::explore_presentation();
            let mut snapshot = crate::view_model::test_support::offered_explore();
            snapshot.scene.categories = (0..256)
                .map(|category| generated::ClassName {
                    value: format!("class {category}"),
                })
                .collect();
            snapshot.scene.objects = if referenced {
                vec![crate::view_model::test_support::annotation_object(255); 2]
            } else {
                Vec::new()
            };
            install_explore(frame, &snapshot);
            let mut candidate = pending(frame).unwrap();
            let detail = candidate.content.detail().unwrap();
            let cloned = candidate.content.clone().detail().unwrap();
            assert_eq!(detail.labels.len(), usize::from(referenced));
            assert!(Arc::ptr_eq(&detail.labels, &cloned.labels));
            assert!(Arc::ptr_eq(&detail.explore, &cloned.explore));
            assert!(super::super::accept_publication(frame));
            let read = super::super::SampleRead::acquire(frame).unwrap();
            candidate.read = Some(read.clone());
            candidate.complete = false;
            let surface = candidate.surface;
            let mut image = super::super::ImagePublication {
                surface,
                completed: None,
                retained_read: None,
                pending_sample: Some(candidate),
                content: Content::default(),
                placement: Placement::Contain,
            };
            super::super::authorize_draw(Some(frame));
            assert!(image.submitted_draw(surface).is_some());
            assert!(image.promote(frame, &model).is_none());
            image.complete(frame);
            assert!(image.promote(frame, &model).is_some());
            let completed = image.content.detail().unwrap();
            assert!(Arc::ptr_eq(&detail.labels, &completed.labels));
            assert!(Arc::ptr_eq(&detail.explore, &completed.explore));
            assert_eq!(Arc::strong_count(&read), 2);

            // New physical storage with unchanged numeric content identities
            // still owns its independently prepared immutable metadata.
            let replacement = FrameReady {
                slot: 1,
                presentation_revision: frame.presentation_revision + 1,
                ..frame
            };
            snapshot.scene.categories[255].value = "replacement".into();
            install_explore(replacement, &snapshot);
            let mut next = pending(replacement).unwrap();
            let next_detail = next.content.detail().unwrap();
            assert_eq!(next_detail.labels.len(), usize::from(referenced));
            assert!(!Arc::ptr_eq(&detail.labels, &next_detail.labels));
            assert_eq!(
                next_detail.explore.scene.categories[255].value,
                "replacement"
            );
            assert_eq!(detail.explore.scene.categories[255].value, "class 255");
            assert!(super::super::accept_publication(replacement));
            let next_read = super::super::SampleRead::acquire(replacement).unwrap();
            next.read = Some(next_read.clone());
            next.complete = false;
            let next_surface = next.surface;
            image.pending_sample = Some(next);
            assert!(image.promote(replacement, &model).is_none());
            assert_eq!(image.retained().unwrap().frame, Some(frame));
            assert!(Arc::ptr_eq(
                &image.content.detail().unwrap().labels,
                &detail.labels
            ));
            super::super::authorize_draw(Some(replacement));
            let encoded_draw = image.submitted_draw(next_surface).unwrap().clone();
            assert!(Arc::ptr_eq(
                &encoded_draw.content.detail().unwrap().labels,
                &next_detail.labels
            ));
            image.complete(replacement);
            assert!(image.promote(replacement, &model).is_some());
            assert!(Arc::ptr_eq(
                &image.content.detail().unwrap().labels,
                &next_detail.labels
            ));
            assert_releases(&[]);
            super::super::retire_publication(frame);
            super::super::retire_publication(replacement);
            retire(frame);
            retire(replacement);
            assert_releases(&[]);
            drop(read);
            assert_releases(&[frame]);
            drop(image);
            drop(next_read);
            assert_releases(&[frame]);
            drop(encoded_draw);
            assert_releases(&[frame, replacement]);
            // Caption handles survive both releases without holding pixels.
            assert_eq!(detail.labels.len(), usize::from(referenced));
            assert_eq!(next_detail.labels.len(), usize::from(referenced));
            reset_test_releases();
        }
    }

    #[test]
    fn accepted_first_validation_product_shares_metadata_and_cached_content() {
        reset_test_releases();
        let product = crate::view_model::test_support::validation_image_metadata();
        let frame = crate::view_model::test_support::physical_frame(
            generated::presentation_source_session(generated::PresentationSourceKind::Validation),
            product.frame.revision,
            1,
            product.frame.extent.width,
            product.frame.extent.height,
        );
        let bytes = encode(
            product.frame.clone(),
            encode_product(generated::ApplicationSystem::Validation, product),
            None,
        );
        install(frame, frame.content_width, frame.content_height, 1, &bytes).unwrap();
        let surface = surface(frame).unwrap();
        assert!(super::super::drawable_validation(surface).is_none());
        assert!(super::super::accept_publication(frame));
        let (_, first) =
            super::super::drawable_validation(surface).expect("initial shader admission");
        let (_, next) = super::super::drawable_validation(surface).unwrap();
        assert!(Arc::ptr_eq(&first, &next));
        let pending = pending(frame).unwrap();
        let WorkspaceImageProduct::Validation(native) = pending.content.product.as_ref().unwrap()
        else {
            panic!("wrong native product")
        };
        assert!(Arc::ptr_eq(native, &first.metadata));
        assert_eq!(first.metadata.samples[0].identity.generation, 7);
        assert!(super::super::drawable_prediction(surface).is_none());
        retire(frame);
        assert!(super::super::drawable_validation(surface).is_none());
        reset_test_releases();
    }
}
