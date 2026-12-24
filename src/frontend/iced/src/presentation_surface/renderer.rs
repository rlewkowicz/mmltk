#[path = "../../../../../third_party/firefox/gfx/wgpu_bindings/src/mmltk_workspace_texture_claim.rs"]
mod texture_claim;
use super::geometry::*;
#[cfg(test)]
use super::surface_for_content_session;
#[cfg(test)]
use super::{Program, WorkspaceViewport};
use super::{Role, Surface, gallery, labels, metadata, pixel_trace};
pub(super) use crate::generated::SourceSampling;
use crate::generated::{
    LiveImageMetadata, SAMPLING_ENVELOPE_BYTES, SAMPLING_TAG, SamplingIdentity,
};
use iced::widget::shader::{self, Viewport};
#[cfg(test)]
use iced::{Event, Point, mouse};
use iced::{Rectangle, wgpu};
use std::borrow::Cow;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use texture_claim::TextureClaim;
#[cfg(target_arch = "wasm32")]
use wasm_bindgen::JsCast;
#[cfg(target_arch = "wasm32")]
use wasm_bindgen::closure::Closure;

// The application interprets the sampling envelope paired by Firefox.
impl SourceSampling {
    pub fn decode(
        bytes: &[u8],
        width: u32,
        height: u32,
        claim: TextureClaim,
        arena: (u64, u64),
        transfer: u64,
    ) -> Option<(Option<Self>, &[u8])> {
        if !bytes.starts_with(&SAMPLING_TAG.to_le_bytes()) {
            return Some((None, bytes));
        }
        let id = SamplingIdentity::from_wire(bytes)?;
        if id.reserved != 0
            || id.generation == 0
            || (id.high, id.low) != arena
            || id.transfer != transfer
            || (id.source_high, id.source_low) != claim.allocation
            || id.layer != claim.layer
            || id.slot != claim.slot
            || id.session != claim.session
            || id.sequence != claim.sequence
            || id.publication != claim.publication
        {
            return None;
        }
        let sampling = Self::from_wire(
            bytes.get(std::mem::size_of::<SamplingIdentity>()..SAMPLING_ENVELOPE_BYTES)?,
        )?;
        Some((
            Some(sampling.checked(width, height)?),
            bytes.get(SAMPLING_ENVELOPE_BYTES..)?,
        ))
    }
}

thread_local! {
    static SURFACE_TRACE_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}
// Correlates opt-in draw diagnostics only; it never participates in rendering
// eligibility, graphics ownership, or completion scheduling.
static NEXT_DRAW_DIAGNOSTIC: AtomicU64 = AtomicU64::new(1);

pub(crate) fn initialize_diagnostics(surface_trace: bool, pixel_trace: bool) {
    SURFACE_TRACE_ENABLED.with(|flag| flag.set(surface_trace));
    #[cfg(target_arch = "wasm32")]
    let _ = js_sys::Reflect::set(
        &js_sys::global(),
        &"mmltkSurfaceTraceEnabled".into(),
        &surface_trace.into(),
    );
    pixel_trace::initialize(surface_trace && pixel_trace);
}

pub(crate) fn surface_trace_enabled() -> bool {
    SURFACE_TRACE_ENABLED.with(std::cell::Cell::get)
}

#[cfg(target_arch = "wasm32")]
pub(crate) fn trace_surface(event: &str, surface: Surface) {
    trace_surface_request(event, surface, surface, "");
}

#[cfg(target_arch = "wasm32")]
pub(crate) fn trace_frame(event: &str, frame: FrameReady) {
    if surface_trace_enabled() {
        emit_surface_trace(&format!(
            "{{\"event\":\"iced.frame.{event}\",\"surface\":\"{:016x}{:016x}\",\"source_revision\":{}{}}}",
            frame.high,
            frame.low,
            frame.content_sequence,
            frame_trace_fields(Some(frame)),
        ));
    }
}

// One projection of the physical native receipt. Sample notifications carry
// the receipt by value, including when the requested surface has since changed.
#[cfg(any(target_arch = "wasm32", test))]
pub(super) fn frame_trace_fields(frame: Option<FrameReady>) -> String {
    format!(
        ",\"frame_revision\":{},\"presentation_revision\":{},\"content_session\":{},\"layer\":{},\"slot\":{},\"content_width\":{},\"content_height\":{},\"source\":\"{:016x}{:016x}\",\"direct_sampling\":{}",
        frame.map_or(0, |f| f.content_sequence),
        frame.map_or(0, |f| f.presentation_revision),
        frame.map_or(0, |f| f.content_session),
        frame.map_or(0, |f| f.layer),
        frame.map_or(0, |f| f.slot),
        frame.map_or(0, |f| f.content_width),
        frame.map_or(0, |f| f.content_height),
        frame.map_or(0, |f| f.source_high),
        frame.map_or(0, |f| f.source_low),
        frame.is_some_and(|f| f.direct_sampling),
    )
}

#[cfg(any(target_arch = "wasm32", test))]
pub(crate) fn surface_trace_fields(surface: Surface, requested: impl Into<(u64, u64)>) -> String {
    let (requested_high, requested_low) = requested.into();
    format!(
        "\"surface\":\"{:016x}{:016x}\",\"requested_surface\":\"{:016x}{:016x}\",\"width\":{},\"height\":{}{}",
        surface.high,
        surface.low,
        requested_high,
        requested_low,
        surface.width,
        surface.height,
        frame_trace_fields(surface.frame),
    )
}

#[cfg(not(target_arch = "wasm32"))]
pub(crate) fn trace_frame(_event: &str, _frame: FrameReady) {}

#[cfg(target_arch = "wasm32")]
fn trace_surface_request(event: &str, surface: Surface, requested: Surface, control: &str) {
    if !surface_trace_enabled() {
        return;
    }
    let line = format!(
        "{{\"event\":\"iced.surface.{event}\",\"control\":\"{control}\",{}}}",
        surface_trace_fields(surface, requested),
    );
    emit_surface_trace(&line);
}

#[cfg(target_arch = "wasm32")]
fn trace_draw_receipt(
    event: &str,
    surface: Surface,
    requested: Surface,
    control: &str,
    draw_identity: u64,
    image: Rectangle,
) {
    if surface_trace_enabled() {
        emit_surface_trace(&format!(
            "{{\"event\":\"{event}\",\"control\":\"{control}\",\"draw_identity\":{draw_identity},\"image\":{},{}}}",
            trace_rectangle(image),
            surface_trace_fields(surface, requested),
        ));
    }
}

#[cfg(target_arch = "wasm32")]
fn trace_rectangle(rect: Rectangle) -> String {
    format!("[{},{},{},{}]", rect.x, rect.y, rect.width, rect.height)
}

#[cfg(target_arch = "wasm32")]
pub(crate) fn emit_surface_trace(line: &str) {
    if !surface_trace_enabled() {
        return;
    }
    // This clock is local to this document, not the native monotonic clock.
    // The origin distinguishes a replacement document in the same trace file.
    let timed = line.strip_suffix('}').and_then(|object| {
        let performance = web_sys::window()?.performance()?;
        Some(format!(
            "{object},\"browser_monotonic_ms\":{},\"browser_time_origin_ms\":{}}}",
            performance.now(),
            performance.time_origin(),
        ))
    });
    let line = timed.as_deref().unwrap_or(line);
    let global = js_sys::global();
    if let Ok(candidate) =
        js_sys::Reflect::get(global.as_ref(), &wasm_bindgen::JsValue::from_str("dump"))
        && let Some(dump) = candidate.dyn_ref::<js_sys::Function>()
    {
        let output = wasm_bindgen::JsValue::from_str(&(line.to_owned() + "\n"));
        if dump.call1(global.as_ref(), &output).is_ok() {
            return;
        }
    }
    web_sys::console::error_1(&wasm_bindgen::JsValue::from_str(line));
}

#[cfg(target_arch = "wasm32")]
pub(crate) fn gallery_trace_fields(
    snapshot: Option<&crate::generated::ExploreImageMetadata>,
) -> String {
    snapshot.map_or_else(String::new, |snapshot| format!(
        ",\"source_kind\":{},\"source_instance\":{},\"source_revision\":{},\"clean_revision\":{},\"source_observation_revision\":{},\"dataset_identity\":{},\"gallery_generation\":{},\"ready_slots\":{:?},\"columns\":{},\"rows\":{},\"first_row\":{},\"matching_count\":{},\"visible_indices\":{:?},\"row_capacity\":{},\"row_origin\":{},\"card_extent\":{},\"augmentation_enabled\":{},\"augmentation_seed\":{}",
        crate::generated::presentation_source_session(snapshot.frame.source.kind), snapshot.frame.source.instance, snapshot.frame.revision,
        crate::generated::visual_clean_content_identity(&snapshot.frame).revision, snapshot.revision,
        snapshot.dataset.identity, snapshot.gallery.generation, snapshot.gallery.slots,
        snapshot.viewport.columns, snapshot.viewport.rowcount, snapshot.viewport.firstrow,
        snapshot.order.matchingcount, snapshot.order.visibleindices,
        snapshot.gallery.layout.rowcapacity, snapshot.gallery.layout.roworigin, snapshot.gallery.layout.cardextent,
        snapshot.augmentation.enabled, snapshot.augmentation.seed,
    ))
}

#[cfg(target_arch = "wasm32")]
fn trace_image(
    event: &str,
    control: &str,
    surface: Surface,
    requested: Surface,
    snapshot: Option<&crate::generated::ExploreImageMetadata>,
    geometry: Option<(Rectangle, Option<(Rectangle, Rectangle, f32, Placement)>)>,
    draw_identity: u64,
) {
    if !surface_trace_enabled() {
        return;
    }
    let Some(_) = surface.frame else {
        return;
    };
    let geometry = geometry.map_or_else(String::new, |(bounds, visible)| {
        let visible = visible.map_or_else(String::new, |(image, clip, scale, placement)| {
            let preview = snapshot.map_or_else(String::new, |entry| {
                gallery::Sheet::displayed(image, entry, placement, scale).trace_fields()
            });
            format!(
                ",\"image\":{},\"clip\":{}{preview}",
                trace_rectangle(image),
                trace_rectangle(clip)
            )
        });
        format!(",\"bounds\":{}{visible}", trace_rectangle(bounds))
    });
    emit_surface_trace(&format!(
        "{{\"event\":\"iced.surface.{event}\",\"control\":\"{control}\",\"draw_identity\":{draw_identity},{}{}{}{geometry}}}",
        surface_trace_fields(surface, requested),
        gallery_trace_fields(snapshot),
        surface
            .frame
            .map_or_else(String::new, metadata::trace_fields),
    ));
}

#[cfg(not(target_arch = "wasm32"))]
fn trace_image(
    _event: &str,
    _control: &str,
    _surface: Surface,
    _requested: Surface,
    _snapshot: Option<&crate::generated::ExploreImageMetadata>,
    _geometry: Option<(Rectangle, Option<(Rectangle, Rectangle, f32, Placement)>)>,
    _draw_identity: u64,
) {
}

fn trace_draw(
    event: &str,
    control: &str,
    draw: &PreparedDraw,
    clip: Rectangle,
    draw_identity: u64,
) {
    if !surface_trace_enabled() {
        return;
    }
    trace_image(
        event,
        control,
        draw.surface,
        draw.requested,
        draw.gallery.as_ref().map(|value| value.metadata.as_ref()),
        Some((
            draw.bounds,
            Some((
                draw.bindings.key.image,
                clip,
                draw.scale_factor,
                draw.placement,
            )),
        )),
        draw_identity,
    );
}

#[cfg(target_arch = "wasm32")]
pub(super) fn trace_gallery_source(snapshot: &crate::generated::ExploreImageMetadata) {
    if surface_trace_enabled()
        && snapshot.gallery.generation != 0
        && snapshot.frame.source.instance != 0
        && snapshot.frame.revision != 0
    {
        emit_surface_trace(&format!(
            "{{\"event\":\"iced.gallery.source\",\"content_session\":{},\"content_width\":{},\"content_height\":{}{} }}",
            crate::generated::presentation_source_session(snapshot.frame.source.kind),
            snapshot.frame.extent.width,
            snapshot.frame.extent.height,
            gallery_trace_fields(Some(snapshot)),
        ));
    }
}

#[cfg(not(target_arch = "wasm32"))]
pub(super) fn trace_gallery_source(_snapshot: &crate::generated::ExploreImageMetadata) {}

pub(crate) fn trace_atlas_stage(stage: &str, draw: &crate::integration_control::AtlasDraw) {
    if !surface_trace_enabled() {
        return;
    }
    trace_image(
        "scroll_stage",
        stage,
        draw.surface,
        draw.surface,
        Some(&draw.snapshot),
        Some((
            draw.bounds,
            Some((
                draw.image,
                draw.clip,
                draw.scale,
                gallery::project(&draw.snapshot, draw.featured),
            )),
        )),
        0,
    );
}

#[cfg(not(target_arch = "wasm32"))]
pub(crate) fn trace_surface(_event: &str, _surface: Surface) {}

#[cfg(not(target_arch = "wasm32"))]
fn trace_surface_request(_event: &str, _surface: Surface, _requested: Surface, _control: &str) {}

const MAILBOX_SLOTS: u32 = texture_claim::SLOTS;
// Firefox admits active, candidate, and retiring arenas, each with two slots.
const ARENA_CAPACITY: usize = 3;
pub(super) const SAMPLE_CAPACITY: usize = ARENA_CAPACITY * MAILBOX_SLOTS as usize;
#[derive(Default)]
struct LastDraw {
    detail: Option<(Surface, [u32; 4])>,
    // Ordinary input needs the encoded canvas geometry even after its slot is reused.
    annotation_geometry: Option<(Surface, u64)>,
    // Preserve the drawn crop and native mapping for input and Hold even
    // after slot reuse. Neither the geometry nor the metadata owns pixels.
    live_geometry: Option<(Surface, std::sync::Arc<LiveImageMetadata>)>,
    // Fitted interaction can span many physical publications of one monitor.
    // The encoded geometry owns no pixels, read, or positional metadata.
    preview: Option<(
        crate::generated::LiveFrameGeometry,
        crate::generated::VisualExtent,
    )>,
}
thread_local! {
    static LAST_DRAW: std::cell::RefCell<LastDraw> = const { std::cell::RefCell::new(LastDraw { detail: None, annotation_geometry: None, live_geometry: None, preview: None }) };
    static RELEASED_FRAMES: std::cell::Cell<[Option<FrameReady>; SAMPLE_CAPACITY]> = const { std::cell::Cell::new([None; SAMPLE_CAPACITY]) };
    static BORROWS: std::cell::Cell<[Option<FrameReady>; SAMPLE_CAPACITY]> = const { std::cell::Cell::new([None; SAMPLE_CAPACITY]) };
    // A failed admission requests a wake when physical read custody advances.
    // Ordinary read retirement has no independent view update.
    static ADMISSION_WAITING: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

// Publication metadata is copyable; permission to read an external layer is not.
pub(crate) fn accept_publication(frame: FrameReady) -> bool {
    if publication_admission_blocked(frame) {
        return false;
    }
    if RELEASED_FRAMES.with(|released| {
        released.get().iter().flatten().any(|prior| {
            same_mailbox_slot(*prior, frame)
                && prior.presentation_revision >= frame.presentation_revision
        })
    }) {
        return false;
    }
    BORROWS.with(|borrows| {
        let mut slots = borrows.get();
        if slots
            .iter()
            .flatten()
            .any(|prior| same_mailbox_slot(*prior, frame))
        {
            return false;
        }
        let Some(slot) = slots.iter_mut().find(|slot| slot.is_none()) else {
            return false;
        };
        *slot = Some(frame);
        borrows.set(slots);
        true
    })
}

// Read custody, including submitted draws, outlives page publication retirement.
// Recovery waits for that custody to settle instead of repeatedly selecting.
pub(crate) fn publication_admission_blocked(frame: FrameReady) -> bool {
    let blocked = mailbox_binding(frame).is_none()
        || LIVE_READS.with(|reads| {
            reads
                .borrow()
                .iter()
                .flatten()
                .filter_map(std::sync::Weak::upgrade)
                .any(|read| same_mailbox_slot(read.0, frame))
        })
        || BORROWS.with(|borrows| borrows.get().iter().all(Option::is_some));
    if blocked {
        ADMISSION_WAITING.set(true);
    }
    blocked
}

fn take_publication(frame: FrameReady) -> bool {
    BORROWS.with(|borrows| {
        let mut slots = borrows.get();
        let Some(slot) = slots.iter_mut().find(|slot| **slot == Some(frame)) else {
            return false;
        };
        *slot = None;
        borrows.set(slots);
        true
    })
}

pub(crate) fn retire_publication(frame: FrameReady) {
    // Acquired publications belong to their shared display/read owner.
    if take_publication(frame) {
        release(frame);
    }
}

// Only exact copyable facts cross the unconditional Send callback boundary.
// WebGPU command buffers retain their texture handles; this token retains the
// browser slot permission independently from page-local wrappers.
pub(super) struct SampleRead(FrameReady);

thread_local! {
    static LIVE_READS: std::cell::RefCell<[Option<std::sync::Weak<SampleRead>>; SAMPLE_CAPACITY]> = const { std::cell::RefCell::new([const { None }; SAMPLE_CAPACITY]) };
    static COPY_RECEIPTS: std::cell::Cell<[Option<FrameReady>; SAMPLE_CAPACITY]> = const { std::cell::Cell::new([None; SAMPLE_CAPACITY]) };
}

thread_local! {
    static CAPACITY_ACCEPTANCE: std::cell::RefCell<Option<[Option<std::sync::Arc<SampleRead>>; 2]>> =
        const { std::cell::RefCell::new(None) };
}

fn retain_capacity_sample(read: &std::sync::Arc<SampleRead>) {
    CAPACITY_ACCEPTANCE.with(|owner| {
        let mut owner = owner.borrow_mut();
        let Some(slots) = owner.as_mut() else {
            return;
        };
        if slots.iter().flatten().any(|prior| prior.0 == read.0) {
            return;
        }
        if let Some(slot) = slots.iter_mut().find(|slot| slot.is_none()) {
            trace_frame("capacity_retained", read.0);
            *slot = Some(read.clone());
        }
    });
}

pub(crate) fn begin_capacity_acceptance() -> bool {
    if CAPACITY_ACCEPTANCE.with(|owner| owner.borrow().is_some()) {
        return false;
    }
    let read = RENDERER.with(|renderer| {
        renderer
            .borrow()
            .as_ref()
            .and_then(|renderer| renderer.imported.as_ref())
            .and_then(|imported| imported.image.retained_read.clone())
    });
    let Some(read) = read else {
        return false;
    };
    trace_frame("capacity_initial", read.0);
    CAPACITY_ACCEPTANCE.with(|owner| *owner.borrow_mut() = Some([Some(read), None]));
    true
}

pub(crate) fn capacity_acceptance_slots() -> usize {
    CAPACITY_ACCEPTANCE.with(|owner| {
        let owner = owner.borrow();
        let Some(slots) = owner.as_ref() else {
            return 0;
        };
        match (&slots[0], &slots[1]) {
            (Some(first), Some(second))
                if first.0.high == second.0.high
                    && first.0.low == second.0.low
                    && first.0.slot != second.0.slot =>
            {
                2
            }
            (Some(_), None) => 1,
            _ => 0,
        }
    })
}

pub(crate) fn release_capacity_sample() -> bool {
    // Take before dropping: release dispatch may re-enter page-local owners.
    let read = CAPACITY_ACCEPTANCE.with(|owner| {
        owner
            .borrow_mut()
            .as_mut()
            .and_then(|slots| slots[0].take())
    });
    read.is_some()
}

pub(crate) fn end_capacity_acceptance() {
    let retired = CAPACITY_ACCEPTANCE.with(|owner| owner.borrow_mut().take());
    drop(retired);
}

pub(super) fn copy_completed(frame: FrameReady) -> bool {
    frame.direct_sampling || COPY_RECEIPTS.with(|receipts| receipts.get().contains(&Some(frame)))
}

impl SampleRead {
    pub(super) fn acquire(frame: FrameReady) -> Option<std::sync::Arc<Self>> {
        if !take_publication(frame) || !reserve_release(frame) {
            return None;
        }
        let read = std::sync::Arc::new(Self(frame));
        LIVE_READS.with(|reads| {
            let mut reads = reads.borrow_mut();
            let slot = reads
                .iter_mut()
                .find(|slot| slot.as_ref().is_none_or(|read| read.strong_count() == 0))
                .expect("bounded active, candidate and retiring arena slots");
            *slot = Some(std::sync::Arc::downgrade(&read));
        });
        retain_capacity_sample(&read);
        Some(read)
    }
}

fn settle_sample(frame: FrameReady) {
    metadata::retire(frame);
    RELEASED_FRAMES.with(|released| {
        let mut slots = released.get();
        remember_frame(&mut slots, frame);
        released.set(slots);
    });
    COPY_RECEIPTS.with(|receipts| {
        let mut slots = receipts.get();
        for slot in &mut slots {
            if *slot == Some(frame) {
                *slot = None;
            }
        }
        receipts.set(slots);
    });
    dispatch_release(frame);
    drain_retired_textures();
}

impl Drop for SampleRead {
    fn drop(&mut self) {
        settle_sample(self.0);
        if ADMISSION_WAITING.replace(false) {
            notify_surface(Notification::Drawn);
        }
    }
}

// Texture wrappers and their destruction stay on the owning page thread. The
// Send completion payload remains SampleRead's copyable publication facts.
thread_local! {
    static RETIRED_TEXTURES: std::cell::RefCell<[Option<RetiredTexture>; SAMPLE_CAPACITY]> =
        const { std::cell::RefCell::new([const { None }; SAMPLE_CAPACITY]) };
}

struct RetiredTexture {
    surface: Surface,
    texture: wgpu::Texture,
    _lifetime: Option<std::sync::Arc<ImportedTextureLifetime>>,
}

struct ImportedTextureLifetime(Surface);

impl Drop for ImportedTextureLifetime {
    fn drop(&mut self) {
        trace_surface("texture_destroyed", self.0);
    }
}

fn trace_source_texture(event: &str, surface: Surface) {
    if surface.frame.is_some_and(|frame| frame.direct_sampling) {
        trace_surface(event, surface);
    }
}

fn arena_has_readers(surface: Surface) -> bool {
    LIVE_READS.with(|reads| {
        reads
            .borrow()
            .iter()
            .flatten()
            .filter_map(std::sync::Weak::upgrade)
            .any(|read| {
                read.0.high == surface.high
                    && read.0.low == surface.low
                    && surface.frame.is_none_or(|frame| {
                        !frame.direct_sampling
                            || (read.0.source_high == frame.source_high
                                && read.0.source_low == frame.source_low)
                    })
            })
    })
}

fn drain_retired_textures() {
    // Remove owners before calling the browser, so destruction cannot re-enter
    // a borrowed retirement list. The fixed local staging allocates nothing.
    let ready = RETIRED_TEXTURES.with(|retired| {
        let mut retired = retired.borrow_mut();
        std::array::from_fn::<_, SAMPLE_CAPACITY, _>(|index| {
            if retired[index]
                .as_ref()
                .is_some_and(|entry| !arena_has_readers(entry.surface))
            {
                retired[index].take()
            } else {
                None
            }
        })
    });
    for retired in ready.into_iter().flatten() {
        retired.texture.destroy();
        trace_source_texture("source_texture_destroyed", retired.surface);
    }
}

// Direct sources are owned by their views. Compatibility destinations stay
// with the device across publications. Both require explicit destruction
// after the final read of the physical backing.
struct ArenaTexture {
    surface: Surface,
    texture: Option<wgpu::Texture>,
    lifetime: Option<std::sync::Arc<ImportedTextureLifetime>>,
}

impl Drop for ArenaTexture {
    fn drop(&mut self) {
        let Some(texture) = self.texture.take() else {
            return;
        };
        if !arena_has_readers(self.surface) {
            texture.destroy();
            trace_source_texture("source_texture_destroyed", self.surface);
            return;
        }
        RETIRED_TEXTURES.with(|retired| {
            let mut retired = retired.borrow_mut();
            let slot = retired
                .iter_mut()
                .find(|slot| slot.is_none())
                .expect("Firefox admits at most six live physical sample slots");
            *slot = Some(RetiredTexture {
                surface: self.surface,
                texture,
                _lifetime: self.lifetime.clone(),
            });
        });
    }
}

pub(crate) fn drawn_detail() -> Option<(Surface, [u32; 4])> {
    LAST_DRAW.with_borrow(|drawn| drawn.detail)
}

pub(crate) fn drawn_live_geometry() -> Option<(Surface, std::sync::Arc<LiveImageMetadata>)> {
    LAST_DRAW.with_borrow(|drawn| drawn.live_geometry.clone())
}

pub(crate) fn clear_drawn_detail() {
    LAST_DRAW.with_borrow_mut(|drawn| *drawn = LastDraw::default());
}

pub(crate) fn matches_drawn_preview(
    surface: Surface,
    image: &crate::generated::LiveImageMetadata,
) -> bool {
    let Some(frame) = surface.frame else {
        return false;
    };
    frame.matches_content(&image.frame)
        && frame.belongs_to(surface)
        && surface.content_region() == [0, 0, frame.content_width, frame.content_height]
        && LAST_DRAW.with_borrow(|drawn| {
            drawn.preview.as_ref().is_some_and(|(geometry, extent)| {
                geometry == &image.capture && extent == &image.frame.extent
            })
        })
        && has_live_read(frame)
}

fn record_drawn_image(surface: Surface, crop: [u32; 4], placement: Placement, role: Role) {
    let Some(frame) = surface.frame else { return };
    let prediction = metadata::prediction(frame);
    let preview = prediction
        .as_ref()
        .and_then(|objects| objects.live_metadata())
        .filter(|image| {
            placement == Placement::Fitted
                && image.capture.preview
                && crop == [0, 0, frame.content_width, frame.content_height]
        })
        .map(|image| (image.capture.clone(), image.frame.extent.clone()));
    let live_geometry = prediction.as_ref().and_then(|objects| {
        let image = objects.live_metadata()?;
        (!image.capture.preview
            && objects.frame() == &image.frame
            && frame.belongs_to(surface)
            && frame.matches_content(&image.frame)
            && surface.viewer_identity == Some(objects.identity())
            && crop == surface.content_region())
        .then(|| (surface, image.clone()))
    });
    let changed = LAST_DRAW.with_borrow_mut(|drawn| {
        let mut changed = drawn.preview != preview;
        drawn.preview = preview;
        if matches!(role, Role::Annotation | Role::Viewer) || prediction.is_some() {
            changed |= drawn.detail.replace((surface, crop)) != Some((surface, crop));
            drawn.annotation_geometry = (role == Role::Annotation
                && frame.content_session
                    == crate::generated::presentation_source_session(
                        crate::generated::PresentationSourceKind::Annotation,
                    ))
            .then(|| {
                metadata::paired::<crate::generated::AnnotationImageMetadata>(frame)
                    .map(|image| (surface, image.inputdocumentepoch))
            })
            .flatten();
            drawn.live_geometry = live_geometry;
        }
        changed
    });
    if changed {
        notify_surface(Notification::Drawn);
    }
}

#[cfg(test)]
pub(crate) fn record_drawn_detail(surface: Surface, crop: [u32; 4]) {
    record_drawn_image(surface, crop, Placement::Contain, Role::Viewer);
}

#[cfg(test)]
pub(crate) fn record_workspace_draw(surface: Surface, placement: Placement) {
    record_drawn_image(surface, surface.content_region(), placement, Role::Viewer);
}

/// Resolve the encoded surface while its exact publication metadata is still paired.
fn drawn_product() -> Option<(Surface, crate::generated::VisualFrame, PendingImage)> {
    let (surface, crop) = drawn_detail()?;
    let frame = surface.frame?;
    let paired = metadata::pending(frame)?;
    let product = metadata::product(frame)?;
    if !paired.view_ready
        || paired.surface.frame != Some(frame)
        || !same_allocation(surface, paired.surface)
        || !frame.belongs_to(surface)
        || !frame.matches_content(&product)
        || crop != surface.content_region()
    {
        return None;
    }
    Some((surface, product, paired))
}

pub(crate) fn drawn_annotation(
    assist_revision: Option<u64>,
) -> Option<crate::generated::VisualFrame> {
    let (surface, product, paired) = drawn_product()?;
    // Native Annotation uses the full editable canvas with an omitted content rectangle.
    let implicit_canvas = matches!(
        product.content,
        crate::generated::VisualRegion {
            x: 0,
            y: 0,
            width: 0,
            height: 0
        }
    ) && surface.content_region()
        == [0, 0, product.extent.width, product.extent.height];
    (product.source.kind == crate::generated::PresentationSourceKind::Annotation
        && product.revision != 0
        && product.extent.width != 0
        && product.extent.height != 0
        && (implicit_canvas || metadata::valid_content(&product))
        && surface.frame.is_some_and(has_live_read)
        && paired.content.annotation().is_some_and(|image| {
            image.metadata.frame == product
                && assist_revision.is_none_or(|revision| image.metadata.assistrevision == revision)
        }))
    .then_some(product)
}

pub(crate) fn annotation_draw_matches(
    frame: &crate::generated::VisualFrame,
    assist_revision: Option<u64>,
) -> bool {
    drawn_annotation(assist_revision).as_ref() == Some(frame)
}

fn drawn_viewer() -> Option<(Surface, crate::generated::VisualFrame, metadata::Content)> {
    let (surface, product, paired) = drawn_product()?;
    if !metadata::valid_content(&product) {
        return None;
    }
    let content = paired.content;
    let matches = if let Some(objects) = content.prediction() {
        objects.frame() == &product
            && objects
                .live_metadata()
                .is_none_or(|image| !image.capture.preview)
            && surface.viewer_identity == Some(objects.identity())
    } else if let Some(validation) = content.validation() {
        validation.frame() == &product
            && validation.metadata.detail
            && surface.viewer_identity == paired.surface.viewer_identity
    } else {
        let detail = content.detail()?;
        let (dataset, image) = detail.viewer_identity()?;
        detail.frame() == &product
            && detail.explore.mode == crate::generated::ExploreMode::Detail
            && surface.viewer_identity == Some((dataset, u64::from(image)))
    };
    matches.then_some((surface, product, content))
}

pub(crate) fn drawn_live() -> Option<(
    Surface,
    crate::generated::VisualFrame,
    std::sync::Arc<LiveImageMetadata>,
)> {
    let (surface, product, content) = drawn_viewer()?;
    let objects = content.prediction()?;
    let input = objects.live_metadata()?;
    (objects.input_frame().source.kind == crate::generated::PresentationSourceKind::Live
        && has_live_read(surface.frame?))
    .then(|| (surface, product, input.clone()))
}

pub(crate) fn drawn_viewer_source() -> Option<(
    crate::generated::VisualFrame,
    crate::generated::VisualDocumentFacts,
)> {
    let (_, _, content) = drawn_viewer()?;
    let (frame, document) = content.viewer_source()?;
    Some((frame.clone(), document.clone()))
}

pub(crate) fn explore_annotation_request(
    image: &crate::generated::ExploreImageMetadata,
) -> crate::generated::AnnotationOpen {
    let frame = &image.frame;
    let mut surface = Surface::empty();
    surface.width = frame.extent.width;
    surface.height = frame.extent.height;
    surface.configure_original(frame, frame, image.detail.showoriginaldimensions);
    surface.annotation_request(frame)
}

pub(crate) fn viewer_annotation_request() -> Option<crate::generated::AnnotationOpen> {
    let (surface, product, _) = drawn_viewer()?;
    Some(surface.annotation_request(&product))
}

pub(crate) fn same_mailbox_slot(left: FrameReady, right: FrameReady) -> bool {
    left.high == right.high
        && left.low == right.low
        && left.layer == right.layer
        && left.slot == right.slot
}

pub(crate) fn invalidate_drawn_slot(frame: FrameReady) {
    LAST_DRAW.with_borrow_mut(|drawn| {
        if drawn
            .detail
            .and_then(|(surface, _)| surface.frame)
            .is_some_and(|previous| {
                same_mailbox_slot(previous, frame)
                    && previous.presentation_revision < frame.presentation_revision
            })
        {
            drawn.detail = None;
        }
    });
}
#[cfg(target_arch = "wasm32")]
const FRAME_EVENT: &str = "gpuexternaltextureframe";
#[cfg(target_arch = "wasm32")]
const COPY_EVENT: &str = "gpuexternaltexturecopycomplete";
#[cfg(target_arch = "wasm32")]
const IMPORT_EVENT: &str = "gpuexternaltextureimportready";
#[cfg(target_arch = "wasm32")]
const SETTLED_EVENT: &str = "gpuexternaltexturereadsettled";
#[cfg(target_arch = "wasm32")]
const WITHDRAW_EVENT: &str = "gpuexternaltexturewithdrawn";
#[cfg(target_arch = "wasm32")]
const RETIRE_EVENT: &str = "gpuexternaltextureretiring";
#[cfg(target_arch = "wasm32")]
const SURFACE_EVENTS: [&str; 6] = [
    FRAME_EVENT,
    COPY_EVENT,
    IMPORT_EVENT,
    SETTLED_EVENT,
    WITHDRAW_EVENT,
    RETIRE_EVENT,
];
#[cfg(target_arch = "wasm32")]
const RELEASE_EVENT: &str = "gpuexternaltextureslotrelease";

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct FrameReady {
    pub high: u64,
    pub low: u64,
    pub layer: u32,
    pub slot: u32,
    pub content_session: u64,
    pub content_sequence: u64,
    pub presentation_revision: u64,
    pub content_width: u32,
    pub content_height: u32,
    pub source_high: u64,
    pub source_low: u64,
    pub direct_sampling: bool,
}

impl FrameReady {
    pub(super) fn texture_claim(self) -> TextureClaim {
        let allocation = if self.direct_sampling {
            (self.source_high, self.source_low)
        } else {
            (self.high, self.low)
        };
        TextureClaim {
            allocation,
            layer: self.layer,
            slot: self.slot,
            session: self.content_session,
            sequence: self.content_sequence,
            publication: self.presentation_revision,
        }
    }

    pub(crate) fn matches_content(self, frame: &crate::generated::VisualFrame) -> bool {
        frame.source.instance != 0
            && self.layer == 0
            && self.slot < MAILBOX_SLOTS
            && self.content_session
                == crate::generated::presentation_source_session(frame.source.kind)
            && self.content_sequence == frame.revision
            && self.content_width == frame.extent.width
            && self.content_height == frame.extent.height
    }

    pub(crate) fn belongs_to(self, surface: Surface) -> bool {
        self.high == surface.high
            && self.low == surface.low
            && self.content_width <= surface.width
            && self.content_height <= surface.height
    }

    fn parse(detail: &str) -> Option<Self> {
        let mut fields = detail.split(':');
        let id = fields.next()?;
        if id.len() != 32 || !id.bytes().all(|value| value.is_ascii_hexdigit()) {
            return None;
        }
        let ready = Self {
            high: u64::from_str_radix(&id[..16], 16).ok()?,
            low: u64::from_str_radix(&id[16..], 16).ok()?,
            layer: fields.next()?.parse().ok()?,
            slot: fields.next()?.parse().ok()?,
            content_session: fields.next()?.parse().ok()?,
            content_sequence: fields.next()?.parse().ok()?,
            presentation_revision: fields.next()?.parse().ok()?,
            content_width: fields.next()?.parse().ok()?,
            content_height: fields.next()?.parse().ok()?,
            source_high: 0,
            source_low: 0,
            direct_sampling: false,
        };
        let source = fields.next()?;
        if source.len() != 32 || !source.is_ascii() {
            return None;
        }
        let mut ready = ready;
        ready.source_high = u64::from_str_radix(&source[..16], 16).ok()?;
        ready.source_low = u64::from_str_radix(&source[16..], 16).ok()?;
        ready.direct_sampling = match fields.next()? {
            "0" => false,
            "1" => true,
            _ => return None,
        };
        (fields.next().is_none()
            && ready.layer == 0
            && (ready.content_session != 0 || ready.content_sequence != 0)
            && ready.presentation_revision != 0
            && ((ready.slot < MAILBOX_SLOTS
                && ready.content_width != 0
                && ready.content_height != 0)
                || (ready.slot == u32::MAX
                    && ready.content_width == 0
                    && ready.content_height == 0
                    && ready.source_high == 0
                    && ready.source_low == 0
                    && !ready.direct_sampling)))
            .then_some(ready)
    }
}

#[cfg(target_arch = "wasm32")]
pub fn subscription() -> iced::Subscription<Notification> {
    iced::Subscription::run(frame_stream)
}

#[derive(Debug, Clone, Copy)]
pub enum Notification {
    BindingChanged,
    Withdrawn(Withdrawal),
    ArenaRetiring((u64, u64)),
    Native(FrameReady),
    Copied(FrameReady),
    SampleRejected(FrameReady),
    Drawn,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Withdrawal {
    pub source: u64,
    pub instance: u32,
    pub through: u64,
}
impl Withdrawal {
    pub(crate) fn covers(self, product: &crate::generated::VisualFrame) -> bool {
        crate::generated::presentation_source_session(product.source.kind) == self.source
            && product.source.instance == self.instance
            && product.revision <= self.through
    }

    pub(crate) fn matches(self, frame: FrameReady) -> bool {
        metadata::withdrawn(frame, self)
    }

    fn owns(self, surface: Surface) -> bool {
        surface.frame.is_some_and(|frame| self.matches(frame))
    }
}

#[cfg(any(target_arch = "wasm32", test))]
thread_local! {
    static COMPLETION_WAKE: std::cell::RefCell<Option<(std::rc::Weak<std::cell::RefCell<FrameMailbox>>, std::rc::Rc<iced::futures::task::AtomicWaker>)>> = const { std::cell::RefCell::new(None) };
}

#[cfg(any(target_arch = "wasm32", test))]
fn notify_surface(notification: Notification) {
    COMPLETION_WAKE.with(|notify| {
        if let Some((mailbox, wake)) = notify.borrow().as_ref()
            && let Some(mailbox) = mailbox.upgrade()
        {
            let mut mailbox = mailbox.borrow_mut();
            match notification {
                Notification::SampleRejected(frame) => {
                    remember_rejection(&mut mailbox.rejected_sample, frame);
                    trace_frame("sample_rejection_enqueued", frame);
                }
                Notification::Drawn => mailbox.drawn = true,
                Notification::BindingChanged
                | Notification::Native(_)
                | Notification::Copied(_)
                | Notification::Withdrawn(_)
                | Notification::ArenaRetiring(_) => {
                    unreachable!("native frames arrive through their mailbox")
                }
            }
            wake.wake();
        }
    });
}

#[cfg(not(any(target_arch = "wasm32", test)))]
fn notify_surface(_notification: Notification) {}

#[derive(Default)]
struct FrameMailbox {
    #[cfg(target_arch = "wasm32")]
    bound: bool,
    binding_changed: bool,
    // A malformed later offer cannot supersede failure of an accepted sample.
    // These facts have independent producers and must both reach the controller.
    withdrawn: Vec<Withdrawal>,
    retiring: Vec<(u64, u64)>,
    rejected_sample: Option<FrameReady>,
    rejected_publication: Option<FrameReady>,
    drawn: bool,
    frames: [Option<FrameReady>; 1],
    copied: [Option<FrameReady>; SAMPLE_CAPACITY],
    next_layer: usize,
}

fn remember_frame(slots: &mut [Option<FrameReady>; SAMPLE_CAPACITY], frame: FrameReady) {
    if let Some(slot) = slots
        .iter_mut()
        .find(|slot| slot.is_some_and(|prior| same_mailbox_slot(prior, frame)))
    {
        if slot.is_none_or(|prior| prior.presentation_revision <= frame.presentation_revision) {
            *slot = Some(frame);
        }
        return;
    }
    let index = slots.iter().position(Option::is_none).unwrap_or_else(|| {
        slots
            .iter()
            .enumerate()
            .min_by_key(|(_, slot)| slot.map(|frame| frame.presentation_revision))
            .expect("bounded receipt storage")
            .0
    });
    // Independent arena notifications can arrive out of presentation order.
    slots[index] = Some(frame);
}

fn remember_rejection(slot: &mut Option<FrameReady>, frame: FrameReady) {
    if slot.is_none_or(|prior| prior.presentation_revision < frame.presentation_revision) {
        *slot = Some(frame);
    }
}

impl FrameMailbox {
    fn complete(&mut self, frame: FrameReady) {
        remember_frame(&mut self.copied, frame);
    }
    fn next_notification(&mut self) -> Option<Notification> {
        if std::mem::take(&mut self.binding_changed) {
            return Some(Notification::BindingChanged);
        }
        if let Some(withdrawal) = self.withdrawn.pop() {
            return Some(Notification::Withdrawn(withdrawal));
        }
        if let Some(arena) = self.retiring.pop() {
            return Some(Notification::ArenaRetiring(arena));
        }
        self.copied
            .iter_mut()
            .find_map(Option::take)
            .map(Notification::Copied)
            .or_else(|| self.pop().map(Notification::Native))
            .or_else(|| {
                self.rejected_sample
                    .take()
                    .map(Notification::SampleRejected)
            })
            .or_else(|| {
                self.rejected_publication
                    .take()
                    .map(Notification::SampleRejected)
            })
            .or_else(|| std::mem::take(&mut self.drawn).then_some(Notification::Drawn))
    }

    fn push(&mut self, frame: FrameReady) -> Option<FrameReady> {
        let slot = &mut self.frames[frame.layer as usize];
        if slot.is_some_and(|prior| prior.presentation_revision >= frame.presentation_revision) {
            return (*slot != Some(frame)).then_some(frame);
        }
        slot.replace(frame)
    }

    fn pop(&mut self) -> Option<FrameReady> {
        for offset in 0..self.frames.len() {
            let layer = (self.next_layer + offset) % self.frames.len();
            if let Some(frame) = self.frames[layer].take() {
                self.next_layer = (layer + 1) % self.frames.len();
                return Some(frame);
            }
        }
        None
    }
}

impl Drop for FrameMailbox {
    fn drop(&mut self) {
        for frame in self.frames.iter_mut().filter_map(Option::take) {
            release(frame);
        }
    }
}

#[cfg(any(target_arch = "wasm32", test))]
fn receive_frame_offer(
    pending: &std::cell::RefCell<FrameMailbox>,
    ready: FrameReady,
    install: impl FnOnce() -> bool,
) -> bool {
    trace_frame("offer_received", ready);
    // A repeated notification carries no additional read or metadata.
    if metadata::surface(ready).is_some() {
        return false;
    }
    if install() {
        // Reuse of drawn storage is local to a slot, even when a newer
        // publication in another slot already owns the layer mailbox.
        invalidate_drawn_slot(ready);
        let displaced = pending.borrow_mut().push(ready);
        // Release may synchronously reenter the listener.
        if let Some(displaced) = displaced {
            release(displaced);
        }
    } else {
        trace_frame("metadata_refused", ready);
        release(ready);
        remember_rejection(&mut pending.borrow_mut().rejected_publication, ready);
    }
    true
}

#[cfg(target_arch = "wasm32")]
fn install_frame_metadata(
    detail: &wasm_bindgen::JsValue,
    ready: FrameReady,
    receive: &mut Vec<u8>,
) -> bool {
    let integer = |name: &str| {
        js_sys::Reflect::get(detail, &name.into())
            .ok()
            .and_then(|value| value.as_f64())
            .filter(|value| {
                value.is_finite()
                    && value.fract() == 0.0
                    && *value > 0.0
                    && *value <= u32::MAX as f64
            })
            .map(|value| value as u32)
    };
    let metadata = js_sys::Reflect::get(detail, &"metadata".into())
        .ok()
        .and_then(|value| value.dyn_into::<js_sys::Uint8Array>().ok());
    let transfer = js_sys::Reflect::get(detail, &"transfer".into())
        .ok()
        .and_then(|value| value.as_string())
        .and_then(|value| u64::from_str_radix(&value, 16).ok());
    integer("capacityWidth")
        .zip(integer("capacityHeight"))
        .zip(transfer)
        .zip(metadata)
        .is_some_and(|(((width, height), transfer), bytes)| {
            let length = bytes.length() as usize;
            let trace = surface_trace_enabled()
                .then(|| (iced::time::Instant::now(), length > receive.capacity()));
            let Some(storage) = metadata::receive_storage(receive, length) else {
                return false;
            };
            let copied = bytes.copy_to_uninit(storage);
            if let Some((start, grew)) = trace {
                let copy_ns = start.elapsed().as_nanos();
                emit_surface_trace(&format!(
                    r#"{{"event":"iced.frame.metadata_receive","metadata_bytes":{length},"receive_ns":{copy_ns},"receive_allocations":{}{}}}"#,
                    u8::from(grew), frame_trace_fields(Some(ready))
                ));
            }
            match metadata::install(ready, width, height, transfer, copied) {
                Ok(()) => {
                    trace_frame("metadata_installed", ready);
                    true
                }
                Err(error) => {
                    if surface_trace_enabled() {
                        let detail = js_sys::JSON::stringify(
                            &wasm_bindgen::JsValue::from_str(&error),
                        )
                        .ok()
                        .and_then(|value| value.as_string())
                        .unwrap_or_else(|| "\"metadata admission failed\"".into());
                        emit_surface_trace(&format!(
                            "{{\"event\":\"iced.frame.metadata_rejected\",\"error\":{detail},\"surface\":\"{:016x}{:016x}\"{}}}",
                            ready.high,
                            ready.low,
                            frame_trace_fields(Some(ready)),
                        ));
                    }
                    false
                }
            }
        })
}

#[cfg(target_arch = "wasm32")]
fn frame_stream() -> impl iced::futures::Stream<Item = Notification> {
    use iced::futures::{future::poll_fn, stream::unfold, task::AtomicWaker};
    use std::{cell::RefCell, rc::Rc, task::Poll};

    let mailbox = Rc::new(RefCell::new(FrameMailbox::default()));
    let wake = Rc::new(AtomicWaker::new());
    COMPLETION_WAKE
        .with(|notify| *notify.borrow_mut() = Some((Rc::downgrade(&mailbox), wake.clone())));
    let listener = web_sys::window().and_then(|window| {
        let pending = mailbox.clone();
        let notify = wake.clone();
        let mut receive = Vec::new();
        let callback = Closure::wrap(Box::new(move |event: web_sys::Event| {
            let Some(event) = event.dyn_ref::<web_sys::CustomEvent>() else {
                return;
            };
            if !event.is_trusted() {
                return;
            }
            if event.type_() == RETIRE_EVENT {
                let Some(arena) = event
                    .detail()
                    .as_string()
                    .and_then(|id| texture_claim::allocation_id(&id))
                else {
                    return;
                };
                let mut inbox = pending.borrow_mut();
                // A live page destination or offer holds physical retirement
                // open. Ignore arenas never claimed or offered to this page.
                let owned = BORROWS.with(|borrows| {
                    borrows
                        .get()
                        .iter()
                        .flatten()
                        .any(|frame| (frame.high, frame.low) == arena)
                }) || RENDERER.with_borrow(|renderer| {
                    renderer
                        .as_ref()
                        .is_some_and(|owner| owner.has_destination(arena))
                });
                let affected = owned || metadata::has_arena(arena);
                if owned && !inbox.retiring.contains(&arena) {
                    inbox.retiring.push(arena);
                }
                inbox.drawn |= affected;
                let unused = inbox.frames[0].filter(|frame| (frame.high, frame.low) == arena);
                if unused.is_some() {
                    inbox.frames[0] = None;
                }
                drop(inbox);
                // An Iced Native message may already have left this inbox.
                // Invalidate its unacquired offer at the trusted physical edge.
                if affected {
                    metadata::release_unacquired(arena);
                }
                if let Some(frame) = unused {
                    release(frame);
                }
                if affected {
                    notify.wake();
                }
                return;
            }
            if event.type_() == WITHDRAW_EVENT {
                if !pending.borrow().bound {
                    return;
                }
                let Some(identity) = event.detail().as_string() else {
                    return;
                };
                let mut fields = identity.split(':');
                let Some(route) = fields.next() else {
                    return;
                };
                if route != "00000000000000000000000000000000"
                    && texture_claim::allocation_id(route).is_none()
                {
                    return;
                }
                let Some(source) = fields.next().and_then(|value| value.parse().ok()) else {
                    return;
                };
                let Some(instance) = fields.next().and_then(|value| value.parse().ok()) else {
                    return;
                };
                let Some(through) = fields.next().and_then(|value| value.parse().ok()) else {
                    return;
                };
                if fields.next().is_some() || source == 0 || through == 0 {
                    return;
                }
                let withdrawal = Withdrawal {
                    source,
                    instance,
                    through,
                };
                if !crate::generated::PRESENTATION_SOURCE_KIND_VALUES
                    .iter()
                    .any(|kind| {
                        crate::generated::presentation_source_session(*kind) == source
                            && crate::generated::registered_presentation_source(*kind)
                                .is_some_and(|identity| identity.instance == instance)
                    })
                {
                    return;
                }
                let mut inbox = pending.borrow_mut();
                let unused = inbox.frames[0].filter(|frame| withdrawal.matches(*frame));
                if unused.is_some() {
                    inbox.frames[0] = None;
                }
                if !inbox.withdrawn.iter().any(|prior| {
                    prior.source == source && prior.instance == instance && prior.through >= through
                }) {
                    inbox
                        .withdrawn
                        .retain(|prior| prior.source != source || prior.instance != instance);
                    inbox.withdrawn.push(withdrawal);
                }
                drop(inbox);
                if let Some(frame) = unused {
                    release(frame);
                }
                notify.wake();
                return;
            }
            if event.type_() == IMPORT_EVENT {
                if crate::integration_control::reporting_enabled()
                    && let Some(identity) = event.detail().as_string()
                    && let Some(requested) = texture_claim::allocation_id(&identity)
                {
                    RENDERER.with(|renderer| {
                        if let Some(owner) = renderer.borrow_mut().as_mut() {
                            owner.arm_pending_handoff_reconstruction(requested);
                        }
                    });
                }
                pending.borrow_mut().drawn = true;
                notify.wake();
                return;
            }
            let detail = event.detail();
            let Some(ready) = js_sys::Reflect::get(&detail, &"identity".into())
                .ok()
                .and_then(|identity| {
                    identity
                        .as_string()
                        .and_then(|value| FrameReady::parse(&value))
                })
            else {
                return;
            };
            if ready.slot >= MAILBOX_SLOTS {
                return;
            }
            if event.type_() == SETTLED_EVENT {
                if !ready.direct_sampling {
                    return;
                }
                trace_frame("read_settlement_received", ready);
                // This acknowledges the native timeline release; it changes no
                // page-local image, custody or admission state. SampleRead's
                // drop wakes blocked local admission, and new offers/arena
                // retirement have their own notifications. Redrawing here
                // rebuilds the whole UI once more for each retired frame.
                return;
            }
            if event.type_() == COPY_EVENT {
                pending.borrow_mut().complete(ready);
                notify.wake();
                return;
            }
            if !pending.borrow().bound {
                release(ready);
                return;
            }
            if receive_frame_offer(&pending, ready, || {
                install_frame_metadata(&detail, ready, &mut receive)
            }) {
                notify.wake();
            }
        }) as Box<dyn FnMut(web_sys::Event)>);
        for (index, name) in SURFACE_EVENTS.iter().enumerate() {
            if window
                .add_event_listener_with_callback(name, callback.as_ref().unchecked_ref())
                .is_err()
            {
                for prior in &SURFACE_EVENTS[..index] {
                    let _ = window.remove_event_listener_with_callback(
                        prior,
                        callback.as_ref().unchecked_ref(),
                    );
                }
                return None;
            }
        }
        let observe_submissions = Closure::<dyn FnMut(bool)>::new(|enabled| {
            WORKSPACE_RESOURCES.with(|counts| counts.set([0; 4]));
            OBSERVE_SUBMISSIONS.with(|armed| armed.set(enabled));
        });
        let pending = mailbox.clone();
        let notify = wake.clone();
        let binding = Closure::<dyn FnMut(bool)>::new(move |bound| {
            let old = {
                let mut inbox = pending.borrow_mut();
                let old = std::mem::take(&mut *inbox);
                inbox.bound = bound;
                inbox.binding_changed = true;
                old
            };
            if old.bound {
                authorize_draw(None);
                clear_drawn_detail();
                // Drop the old device's caches outside the RefCell. Encoders
                // still own their exact SampleRead and deferred texture destruction.
                let renderer = RENDERER.with_borrow_mut(Option::take);
                drop(renderer);
            }
            drop(old);
            metadata::binding_changed();
            notify.wake();
        });
        let stop_binding = bind_workspace(
            observe_submissions.as_ref().unchecked_ref(),
            binding.as_ref().unchecked_ref(),
        );
        Some(FrameListener {
            window,
            callback,
            stop_binding,
            _observe_submissions: observe_submissions,
            _binding: binding,
        })
    });
    unfold(
        (mailbox, wake, listener),
        |(mailbox, wake, listener)| async move {
            let ready = poll_fn(|context| {
                wake.register(context.waker());
                let mut mailbox = mailbox.borrow_mut();
                mailbox
                    .next_notification()
                    .map_or(Poll::Pending, Poll::Ready)
            })
            .await;
            Some((ready, (mailbox, wake, listener)))
        },
    )
}

#[cfg(target_arch = "wasm32")]
thread_local! {
    static WORKSPACE_RESOURCES: std::cell::Cell<[u32; 4]> = const { std::cell::Cell::new([0;4]) };
    static OBSERVE_SUBMISSIONS: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[cfg(target_arch = "wasm32")]
struct FrameListener {
    window: web_sys::Window,
    callback: Closure<dyn FnMut(web_sys::Event)>,
    stop_binding: js_sys::Function,
    _observe_submissions: Closure<dyn FnMut(bool)>,
    _binding: Closure<dyn FnMut(bool)>,
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/presentation_surface/graphics.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = bindWorkspace)]
    fn bind_workspace(arm: &js_sys::Function, binding: &js_sys::Function) -> js_sys::Function;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = observedWorkspaceProduct)]
    fn observed_workspace_product(
        control: &str,
        arena_high: u64,
        arena_low: u64,
        slot: u32,
        source_high: u64,
        source_low: u64,
        kind: u64,
        source: u64,
        publication: u64,
        run: u64,
        sequence: u64,
        imports: u32,
        uniforms: u32,
        groups: u32,
        textures: u32,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = setWorkspaceReceiptPeer)]
    pub(crate) fn set_workspace_receipt_peer(previous: u64, next: u64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = markWorkspaceFrame)]
    fn mark_workspace_frame(session: u64, revision: u64, publication: u64);
}

#[cfg(target_arch = "wasm32")]
impl Drop for FrameListener {
    fn drop(&mut self) {
        let _ = self.stop_binding.call0(&wasm_bindgen::JsValue::UNDEFINED);
        COMPLETION_WAKE.with(|notify| *notify.borrow_mut() = None);
        for name in SURFACE_EVENTS {
            let _ = self
                .window
                .remove_event_listener_with_callback(name, self.callback.as_ref().unchecked_ref());
        }
    }
}

#[cfg(all(test, not(target_arch = "wasm32")))]
pub fn subscription() -> iced::Subscription<Notification> {
    iced::Subscription::none()
}

pub(crate) struct Primitive {
    pub(super) prepared_slot: AtomicUsize,
    pub(super) submission: Option<std::sync::Arc<dyn Fn() + Send + Sync>>,
    pub(super) surface: Surface,
    pub(super) transform: ViewTransform,
    pub(super) placement: Placement,
    pub(super) card_rgba: u32,
    pub(super) role: Role,
    pub(super) control_id: &'static str,
}

impl Primitive {
    pub(super) const UNPREPARED: usize = usize::MAX;
}

impl std::fmt::Debug for Primitive {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("WorkspacePrimitive")
            .field("surface", &self.surface)
            .finish_non_exhaustive()
    }
}

impl shader::Primitive for Primitive {
    type Pipeline = Pipeline;

    fn prepare(
        &self,
        pipeline: &mut Pipeline,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        bounds: &Rectangle,
        viewport: &Viewport,
    ) {
        let (pan_x, pan_y) = physical_pan(self.transform, viewport.scale_factor());
        let transform = ViewTransform {
            zoom: self.transform.zoom,
            pan_x,
            pan_y,
        };
        RENDERER.with(|renderer| {
            let mut renderer = renderer.borrow_mut();
            // Explicit application retirement can remove the owner while Iced
            // retains its installed wrapper. Restore only that absent owner.
            let renderer = renderer
                .get_or_insert_with(|| SurfaceRenderer::new(device, queue, pipeline.format));
            renderer.prepare(device, queue, self.surface, self.placement);
            let slot = renderer.prepare_draw(
                self,
                physical_bounds(*bounds, viewport.scale_factor()),
                viewport.scale_factor(),
                transform,
            );
            self.prepared_slot
                .store(slot.unwrap_or(Self::UNPREPARED), Ordering::Relaxed);
        });
    }

    fn draw(
        &self,
        _pipeline: &Pipeline,
        pass: &mut wgpu::RenderPass<'_>,
        _bounds: &Rectangle,
        clip_bounds: &Rectangle<u32>,
        resources: &mut shader::Resources,
    ) -> bool {
        RENDERER.with_borrow(|owner| {
            if let Some(renderer) = owner {
                renderer.draw(pass, *clip_bounds, self, resources);
            }
        });
        true
    }
}

// Iced pipeline installation establishes this component's device owner.
// Shader reconstruction preserves its single-claim imports and completed samples;
// explicit application retirement can clear it while the wrapper stays installed.
thread_local! {
    static RENDERER: std::cell::RefCell<Option<SurfaceRenderer>> = const { std::cell::RefCell::new(None) };
    // One matching domain/control frontier; independent of GPU completion and
    // external sample custody. It can authorize an already-submitted queue read.
    static DRAW_AUTHORIZATION: std::cell::RefCell<DrawAuthorization> = const {
        std::cell::RefCell::new(DrawAuthorization { draw: None })
    };
}

struct DrawAuthorization {
    draw: Option<FrameReady>,
}

pub(crate) fn authorize_draw(frame: Option<FrameReady>) {
    DRAW_AUTHORIZATION.with(|authorization| authorization.borrow_mut().draw = frame);
}

pub(crate) fn reset_reconstruction_probe() {
    RENDERER.with(|renderer| {
        if let Some(renderer) = renderer.borrow_mut().as_mut() {
            renderer.reconstruction_admissions = None;
            renderer.pending_reconstruction = None;
        }
    });
}

pub(crate) fn withdraw_samples(withdrawal: Withdrawal) {
    if DRAW_AUTHORIZATION
        .with_borrow(|auth| auth.draw.is_some_and(|frame| withdrawal.matches(frame)))
    {
        authorize_draw(None);
    }
    if drawn_detail().is_some_and(|(surface, _)| withdrawal.owns(surface)) {
        clear_drawn_detail();
    }
    let removed = RENDERER.with_borrow_mut(|renderer| {
        let owner = renderer.as_mut()?;
        let draws: Vec<_> = owner
            .draws
            .slots
            .iter_mut()
            .filter_map(|slot| {
                slot.as_ref()
                    .is_some_and(|draw| withdrawal.owns(draw.surface))
                    .then(|| slot.take())
                    .flatten()
            })
            .collect();
        let retire = |slot: &mut Option<Imported>| {
            let image = &mut slot.as_mut()?.image;
            let pending = image
                .pending_sample
                .as_ref()
                .is_some_and(|p| withdrawal.owns(p.surface))
                .then(|| image.pending_sample.take())
                .flatten();
            let remove_visible = withdrawal.owns(image.surface);
            let retained = if remove_visible {
                image.completed = None;
                image.surface.frame = None;
                image.content = metadata::Content::default();
                image.retained_read.take()
            } else {
                None
            };
            let bindings = if remove_visible || pending.is_some() {
                Imported::take_idle(slot)
            } else {
                None
            };
            Some((pending, retained, bindings))
        };
        let pending = retire(&mut owner.pending);
        let retained = retire(&mut owner.imported);
        owner.prune_draws();
        Some((draws, pending, retained))
    });
    drop(removed);
    metadata::withdraw(withdrawal);
}

pub(crate) fn retire_destination(arena: (u64, u64)) {
    metadata::release_unacquired(arena);
    // A genuine native Drop ends the destination's ownership. Active page and
    // encoder reads may still render their acquired slot until final settlement.
    let guards = RENDERER.with_borrow_mut(|state| {
        let renderer = state.as_mut()?;
        let destination = renderer
            .copy_destinations
            .iter_mut()
            .find(|slot| {
                slot.as_ref()
                    .is_some_and(|owner| (owner.surface.high, owner.surface.low) == arena)
            })
            .and_then(Option::take);
        let retire = |slot: &mut Option<Imported>| {
            let entry = slot.as_mut()?;
            if (entry.image.surface.high, entry.image.surface.low) != arena {
                return None;
            }
            entry.retiring = true;
            let direct = std::mem::take(&mut entry._arena);
            Some((direct, Imported::take_idle(slot)))
        };
        let imported = retire(&mut renderer.imported);
        let pending = retire(&mut renderer.pending);
        renderer.prune_draws();
        Some((destination, imported, pending))
    });
    drop(guards);
}

pub(crate) fn retire_samples() {
    authorize_draw(None);
    let samples = RENDERER.with(|renderer| {
        let mut renderer = renderer.borrow_mut();
        renderer.as_mut().map(|renderer| {
            // Prepared bindings remain reusable, but render cannot select them
            // without a completed or submitted sample in either image owner.
            let reads = [
                renderer
                    .imported
                    .as_mut()
                    .map(|imported| imported.image.retire()),
                renderer
                    .pending
                    .as_mut()
                    .map(|imported| imported.image.retire()),
            ];
            (reads, renderer.take_idle_retiring())
        })
    });
    clear_drawn_detail();
    // Last-reader settlement can reenter page ownership. All RefCell borrows
    // must end before any sample lease is dropped.
    drop(samples);
}

pub(crate) fn retained_surface() -> Option<Surface> {
    RENDERER.with(|renderer| {
        let renderer = renderer.borrow();
        let image = &renderer.as_ref()?.imported.as_ref()?.image;
        image.retained()
    })
}

// A visible retained image can still be in use while its replacement is in
// flight, independently of producer busy flags and logical snapshot arrival.
pub(super) fn drawing_fallback(requested: Surface, placement: Placement) -> bool {
    if !requested.valid() {
        return false;
    }
    let Some(target) = DRAW_AUTHORIZATION.with_borrow(|authorization| authorization.draw) else {
        return false;
    };
    RENDERER.with_borrow(|renderer| {
        let Some(renderer) = renderer else {
            return false;
        };
        SurfaceRenderer::drawable(&renderer.pending, &renderer.imported, requested, placement)
            .is_some_and(|(_, shown, _)| shown.frame != Some(target))
    })
}

#[derive(Clone)]
pub(crate) enum ExploreDisplay {
    Gallery(Surface, std::sync::Arc<super::labels::GalleryContent>),
    Detail(Surface, DetailContent),
}

impl ExploreDisplay {
    fn paired(
        surface: Surface,
        gallery: Option<&std::sync::Arc<super::labels::GalleryContent>>,
        detail: Option<&DetailContent>,
    ) -> Option<Self> {
        if let Some(gallery) = gallery {
            return Some(Self::Gallery(surface, gallery.clone()));
        }
        detail.map(|detail| Self::Detail(surface, detail.clone()))
    }
}

pub(crate) fn has_live_read(frame: FrameReady) -> bool {
    LIVE_READS.with(|reads| {
        reads
            .borrow()
            .iter()
            .flatten()
            .filter_map(std::sync::Weak::upgrade)
            .any(|read| read.0 == frame)
    })
}

fn can_display_pending(frame: FrameReady, has_content: impl Fn(&ImagePublication) -> bool) -> bool {
    let live = has_live_read(frame);
    let incumbent = RENDERER.with(|renderer| {
        renderer
            .borrow()
            .as_ref()
            .and_then(|renderer| renderer.imported.as_ref())
            .is_some_and(|imported| {
                imported.image.retained().is_some() && has_content(&imported.image)
            })
    });
    // An accepted initial offer constructs the first shader owner. Replacements
    // keep the incumbent until their physical read exists.
    live || (!incumbent && BORROWS.with(|borrows| borrows.get().contains(&Some(frame))))
}

pub(crate) fn explore_display(requested: Option<Surface>) -> Option<ExploreDisplay> {
    if let Some(surface) = requested
        && let Some(frame) = surface.frame
    {
        let accepted = can_display_pending(frame, |image| {
            image.content.gallery().is_some() || image.content.detail().is_some()
        });
        if accepted
            && let Some(paired) = metadata::pending(frame)
            && paired.view_ready
            && same_allocation(surface, paired.surface)
        {
            return ExploreDisplay::paired(
                surface,
                paired.content.gallery(),
                paired.content.detail().as_ref(),
            );
        }
    }
    RENDERER.with(|renderer| {
        let renderer = renderer.borrow();
        let renderer = renderer.as_ref()?;
        for imported in renderer.pending.iter().chain(renderer.imported.iter()) {
            if let Some(pending) = imported.image.pending_sample.as_ref()
                && imported.image.submitted_draw(pending.surface).is_some()
            {
                return ExploreDisplay::paired(
                    pending.surface,
                    pending.content.gallery(),
                    pending.content.detail().as_ref(),
                );
            }
        }
        let image = &renderer.imported.as_ref()?.image;
        image.explore_display(image.retained()?)
    })
}

pub(crate) fn annotation_input_epoch(surface: Option<Surface>) -> Option<u64> {
    LAST_DRAW.with_borrow(|drawn| {
        drawn
            .annotation_geometry
            .filter(|(drawn, epoch)| {
                *epoch != 0
                    && surface.is_none_or(|surface| {
                        drawn.frame == surface.frame && same_allocation(*drawn, surface)
                    })
            })
            .map(|(_, epoch)| epoch)
    })
}
pub(super) fn annotation_viewport(requested: Surface) -> Surface {
    let drawn =
        LAST_DRAW.with_borrow(|drawn| drawn.annotation_geometry.map(|(surface, _)| surface));
    let surface = drawn
        .filter(|shown| {
            requested.valid()
                && requested.frame.is_none_or(|frame| {
                    shown
                        .frame
                        .is_some_and(|prior| prior.content_session == frame.content_session)
                })
                && retained_draw_admitted(*shown, requested, Placement::Contain)
        })
        .or_else(|| drawable_annotation(requested).map(|(surface, _)| surface))
        .unwrap_or(requested);
    Surface {
        fit_revision: requested.fit_revision,
        ..surface
    }
}

pub(crate) fn drawable_annotation(requested: Surface) -> Option<(Surface, AnnotationContent)> {
    RENDERER.with(|renderer| {
        let renderer = renderer.borrow();
        let renderer = renderer.as_ref()?;
        let (_, surface, content) = SurfaceRenderer::drawable(
            &renderer.pending,
            &renderer.imported,
            requested,
            Placement::Contain,
        )?;
        Some((
            Surface {
                fit_revision: requested.fit_revision,
                ..surface
            },
            content.annotation()?,
        ))
    })
}

fn drawable_content<T>(
    requested: Surface,
    kind: crate::generated::PresentationSourceKind,
    pending_content: impl Fn(&PendingImage) -> Option<std::sync::Arc<T>>,
    retained_content: impl Fn(&ImagePublication) -> Option<std::sync::Arc<T>>,
) -> Option<(Surface, std::sync::Arc<T>)> {
    let frame = requested.frame?;
    if frame.content_session != crate::generated::presentation_source_session(kind) {
        return None;
    }
    if can_display_pending(frame, |image| retained_content(image).is_some())
        && let Some(pending) = metadata::pending(frame)
        && pending.view_ready
        && same_allocation(requested, pending.surface)
        && let Some(content) = pending_content(&pending)
    {
        return Some((requested, content));
    }
    RENDERER.with(|renderer| {
        let renderer = renderer.borrow();
        let renderer = renderer.as_ref()?;
        SurfaceRenderer::submitted_draws(&renderer.pending, &renderer.imported, requested)
            .find_map(|(_, pending)| Some((pending.surface, pending_content(pending)?)))
            .or_else(|| {
                let image = &renderer.imported.as_ref()?.image;
                Some((image.retained()?, retained_content(image)?))
            })
    })
}
pub(crate) fn drawable_prediction(
    requested: Surface,
) -> Option<(Surface, std::sync::Arc<labels::PredictionContent>)> {
    drawable_content(
        requested,
        [
            crate::generated::PresentationSourceKind::Predict,
            crate::generated::PresentationSourceKind::Live,
            crate::generated::PresentationSourceKind::Upscale,
        ]
        .into_iter()
        .find(|kind| {
            requested.frame.is_some_and(|frame| {
                frame.content_session == crate::generated::presentation_source_session(*kind)
            })
        })?,
        |pending| pending.content.prediction(),
        |image| image.content.prediction(),
    )
}
pub(crate) fn drawable_validation(
    requested: Surface,
) -> Option<(Surface, std::sync::Arc<labels::ValidationContent>)> {
    drawable_content(
        requested,
        if requested.frame.is_some_and(|frame| {
            frame.content_session
                == crate::generated::presentation_source_session(
                    crate::generated::PresentationSourceKind::Upscale,
                )
        }) {
            crate::generated::PresentationSourceKind::Upscale
        } else {
            crate::generated::PresentationSourceKind::Validation
        },
        |pending| pending.content.validation(),
        |image| image.content.validation(),
    )
}

pub(crate) struct Pipeline {
    format: wgpu::TextureFormat,
}

struct SurfaceRenderer {
    device: wgpu::Device,
    queue: wgpu::Queue,
    format: wgpu::TextureFormat,
    render: wgpu::RenderPipeline,
    layout: wgpu::BindGroupLayout,
    sampler: wgpu::Sampler,
    imported: Option<Imported>,
    pending: Option<Imported>,
    reconstruction_admissions: Option<std::collections::VecDeque<(u64, u64)>>,
    pending_reconstruction: Option<(u64, u64)>,
    copy_destinations: [Option<ArenaTexture>; ARENA_CAPACITY],
    draws: DrawSlots,
}

struct Imported {
    retiring: bool,
    image: ImagePublication,
    views: [wgpu::TextureView; 2],
    diagnostics: Option<DrawDiagnostics>,
    pixel_trace: [Option<std::sync::Arc<pixel_trace::PixelTrace>>; 2],
    _arena: [Option<std::sync::Arc<ArenaTexture>>; 2],
}

#[derive(Default)]
struct DrawDiagnostics {
    drawn_revision: AtomicU64,
    draw_count: AtomicU64,
}

// CPU facts travel with their leased browser pixels, including across an
// advertised replacement and while a newer sample awaits native metadata.
pub(super) struct ImagePublication {
    pub(super) surface: Surface,
    pub(super) pending_sample: Option<PendingImage>,
    pub(super) completed: Option<FrameReady>,
    pub(super) retained_read: Option<std::sync::Arc<SampleRead>>,
    pub(super) content: metadata::Content,
    pub(super) placement: Placement,
}

#[derive(Clone)]
pub(crate) struct AnnotationContent {
    pub(crate) metadata: std::sync::Arc<crate::generated::AnnotationImageMetadata>,
}

#[derive(Clone)]
pub(crate) struct DetailContent {
    pub(super) labels: std::sync::Arc<super::labels::CategoryCaptions>,
    pub(super) explore: std::sync::Arc<crate::generated::ExploreImageMetadata>,
    pub(super) upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
}

impl DetailContent {
    pub(crate) fn new(
        explore: std::sync::Arc<crate::generated::ExploreImageMetadata>,
        upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
    ) -> Self {
        let scene = upscale
            .as_ref()
            .map_or(&explore.scene, |value| &value.scene);
        let membership = explore
            .overlay
            .classselection
            .membership(scene.categories.len());
        let labels = std::sync::Arc::new(super::labels::CategoryCaptions::new(
            &scene.categories,
            &scene.palette,
            scene
                .objects
                .iter()
                .map(|object| object.category)
                .filter(|category| {
                    membership
                        .get(usize::from(*category))
                        .copied()
                        .unwrap_or(false)
                }),
        ));
        Self {
            explore,
            upscale,
            labels,
        }
    }

    pub(crate) fn configure_surface(
        &self,
        mut surface: Surface,
        original: bool,
        fit_revision: u64,
    ) -> Surface {
        surface.viewer_identity = self
            .viewer_identity()
            .map(|(dataset, image)| (dataset, u64::from(image)));
        surface.fit_revision = fit_revision;
        surface.configure_original(self.frame(), self.input_frame(), original);
        surface
    }

    pub(crate) fn viewer_identity(&self) -> Option<(u64, u32)> {
        self.explore
            .selectedimage
            .map(|image| (self.explore.dataset.identity, image))
    }

    pub(crate) fn input_frame(&self) -> &crate::generated::VisualFrame {
        &self.explore.frame
    }

    pub(crate) fn input_document(&self) -> &crate::generated::VisualDocumentFacts {
        &self.explore.document
    }

    pub(crate) fn original_dimensions(&self) -> bool {
        self.explore.detail.showoriginaldimensions
    }

    pub(crate) fn frame(&self) -> &crate::generated::VisualFrame {
        self.upscale
            .as_ref()
            .map_or(&self.explore.frame, |upscale| &upscale.frame)
    }

    pub(crate) fn scene(&self) -> &crate::generated::AnnotationSceneContent {
        self.upscale
            .as_ref()
            .map_or(&self.explore.scene, |upscale| &upscale.scene)
    }

    pub(crate) fn overlay(&self) -> &crate::generated::ExploreOverlay {
        &self.explore.overlay
    }
}

#[derive(Clone)]
pub(super) struct PendingImage {
    pub(super) read: Option<std::sync::Arc<SampleRead>>,
    pub(super) surface: Surface,
    pub(super) content: metadata::Content,
    pub(super) placement: Placement,
    pub(super) complete: bool,
    pub(super) view_ready: bool,
}

impl PendingImage {
    fn authorized_for_draw(&self) -> bool {
        self.view_ready
            && self.surface.frame.is_some()
            && DRAW_AUTHORIZATION
                .with_borrow(|authorization| authorization.draw == self.surface.frame)
    }
}

struct PreparedDraw {
    surface: Surface,
    requested: Surface,
    bounds: Rectangle,
    scale_factor: f32,
    placement: Placement,
    gallery: Option<std::sync::Arc<super::labels::GalleryContent>>,
    bindings: DrawBindings,
}

#[cfg(target_arch = "wasm32")]
fn record_workspace_resource(index: usize) {
    if OBSERVE_SUBMISSIONS.with(std::cell::Cell::get) {
        WORKSPACE_RESOURCES.with(|value| {
            let mut totals = value.get();
            totals[index] = totals[index].saturating_add(1);
            value.set(totals);
        });
    }
}
#[derive(Clone)]
pub(super) struct LinearBinding {
    pub(super) pixels: wgpu::Buffer,
    pub(super) parameters: wgpu::Buffer,
}
impl LinearBinding {
    pub(super) const PARAMETER_BYTES: u64 = std::mem::size_of::<SourceSampling>() as u64;

    pub(super) fn new(
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        frame: FrameReady,
        sampling: SourceSampling,
        previous: &mut Option<(SourceSampling, wgpu::Buffer)>,
    ) -> Self {
        let label = frame.texture_claim().to_string();
        #[cfg(target_arch = "wasm32")]
        record_workspace_resource(0);
        let pixels = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some(&label),
            size: sampling.binding_bytes(),
            usage: wgpu::BufferUsages::STORAGE,
            mapped_at_creation: false,
        });
        let parameters =
            if let Some((_, buffer)) = previous.as_ref().filter(|(args, _)| *args == sampling) {
                buffer.clone()
            } else {
                #[cfg(target_arch = "wasm32")]
                record_workspace_resource(1);
                let parameters = device.create_buffer(&wgpu::BufferDescriptor {
                    label: Some("mmltk sampled source geometry"),
                    size: Self::PARAMETER_BYTES,
                    usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
                    mapped_at_creation: false,
                });
                queue.write_buffer(&parameters, 0, &sampling.wire_bytes());
                *previous = Some((sampling, parameters.clone()));
                parameters
            };
        Self { pixels, parameters }
    }
}
struct DrawBindings {
    uniform: wgpu::Buffer,
    empty: wgpu::Buffer,
    linear: [Option<FrameReady>; 2],
    parameters: [Option<(SourceSampling, wgpu::Buffer)>; 2],
    uniform_read: std::sync::Arc<()>,
    groups: [wgpu::BindGroup; 2],
    views: [wgpu::TextureView; 2],
    key: GeometryKey,
}

impl DrawBindings {
    fn new(
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        layout: &wgpu::BindGroupLayout,
        sampler: &wgpu::Sampler,
        views: &[wgpu::TextureView; 2],
        key: GeometryKey,
    ) -> Self {
        let uniform = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("mmltk widget image geometry"),
            size: GEOMETRY_BYTES as u64,
            usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
            mapped_at_creation: false,
        });
        write_content_geometry(queue, &uniform, key);
        let empty = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("mmltk RGBA sampling parameters"),
            size: LinearBinding::PARAMETER_BYTES,
            usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::STORAGE,
            mapped_at_creation: false,
        });
        Self {
            groups: std::array::from_fn(|index| {
                bind_group(
                    device,
                    layout,
                    sampler,
                    &uniform,
                    &views[index],
                    &empty,
                    None,
                )
            }),
            views: views.clone(),
            empty,
            linear: [None, None],
            parameters: [None, None],
            uniform,
            uniform_read: std::sync::Arc::new(()),
            key,
        }
    }

    fn refresh_views(
        &mut self,
        device: &wgpu::Device,
        layout: &wgpu::BindGroupLayout,
        sampler: &wgpu::Sampler,
        views: &[wgpu::TextureView; 2],
    ) {
        for (index, view) in views.iter().enumerate() {
            if self.views[index] != *view {
                self.groups[index] = bind_group(
                    device,
                    layout,
                    sampler,
                    &self.uniform,
                    view,
                    &self.empty,
                    None,
                );
                self.linear[index] = None;
                self.views[index] = view.clone();
            }
        }
    }

    fn sample(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        layout: &wgpu::BindGroupLayout,
        sampler: &wgpu::Sampler,
        frame: FrameReady,
    ) {
        let index = frame.slot as usize;
        let sampled = metadata::sampling(frame).map(|_| frame);
        if self.linear[index] == sampled {
            return;
        }
        let linear = metadata::linear_binding(frame, |args| {
            LinearBinding::new(device, queue, frame, args, &mut self.parameters[index])
        });
        self.groups[index] = bind_group(
            device,
            layout,
            sampler,
            &self.uniform,
            &self.views[index],
            &self.empty,
            linear.as_ref(),
        );
        self.linear[index] = sampled;
    }
    fn update_geometry(&mut self, queue: &wgpu::Queue, key: GeometryKey) {
        if self.key != key {
            write_content_geometry(queue, &self.uniform, key);
            self.key = key;
        }
    }
}

#[derive(Default)]
struct DrawSlots {
    slots: Vec<Option<PreparedDraw>>,
    used: usize,
}

impl DrawSlots {
    fn claim(&mut self, key: GeometryKey) -> (usize, &mut Option<PreparedDraw>) {
        // Earlier occurrences keep their indices until this encoder is finished.
        // Equal uniform bytes can be shared with an older encoder. A changed
        // uniform needs storage that no outstanding encoder could still read.
        let index = self.used;
        let available = self.slots[index..]
            .iter()
            .position(|slot| {
                slot.as_ref().is_none_or(|draw| {
                    draw.bindings.key == key
                        || std::sync::Arc::strong_count(&draw.bindings.uniform_read) == 1
                })
            })
            .map_or(self.slots.len(), |offset| index + offset);
        if available == self.slots.len() {
            self.slots.push(None);
        }
        if available != index {
            self.slots.swap(index, available);
        }
        self.used += 1;
        (index, &mut self.slots[index])
    }
}

impl Drop for SurfaceRenderer {
    fn drop(&mut self) {
        // Bindings are page-local caches, not encoded readers. Drop them before
        // imported fields begin their last-reader texture retirement.
        self.draws.slots.clear();
    }
}

impl Drop for Imported {
    fn drop(&mut self) {
        trace_surface("import_dropped", self.image.surface);
        // Direct backing follows its views and probes into last-reader
        // retirement. The device retains compatibility storage independently.
    }
}

impl shader::Pipeline for Pipeline {
    fn new(device: &wgpu::Device, queue: &wgpu::Queue, format: wgpu::TextureFormat) -> Self {
        RENDERER.with(|renderer| {
            let mut owner = renderer.borrow_mut();
            // Iced installs this wrapper once in each engine's primitive
            // storage. A new installation establishes its device boundary.
            drop(owner.take());
            *owner = Some(SurfaceRenderer::new(device, queue, format));
        });
        Self { format }
    }

    fn trim(&mut self) {
        RENDERER.with_borrow_mut(|renderer| {
            if let Some(renderer) = renderer {
                renderer.draws.used = 0;
            }
        });
    }
}

impl SurfaceRenderer {
    fn new(device: &wgpu::Device, queue: &wgpu::Queue, format: wgpu::TextureFormat) -> Self {
        let layout = device.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor {
            label: Some("mmltk presentation layout"),
            entries: &[
                wgpu::BindGroupLayoutEntry {
                    binding: 0,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Texture {
                        sample_type: wgpu::TextureSampleType::Float { filterable: true },
                        view_dimension: wgpu::TextureViewDimension::D2,
                        multisampled: false,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 1,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Sampler(wgpu::SamplerBindingType::Filtering),
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 3,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Buffer {
                        ty: wgpu::BufferBindingType::Storage { read_only: true },
                        has_dynamic_offset: false,
                        min_binding_size: None,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 4,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Buffer {
                        ty: wgpu::BufferBindingType::Uniform,
                        has_dynamic_offset: false,
                        min_binding_size: None,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 2,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Buffer {
                        ty: wgpu::BufferBindingType::Uniform,
                        has_dynamic_offset: false,
                        min_binding_size: None,
                    },
                    count: None,
                },
            ],
        });
        let sampler = device.create_sampler(&wgpu::SamplerDescriptor {
            label: Some("mmltk presentation sampler"),
            mag_filter: wgpu::FilterMode::Linear,
            min_filter: wgpu::FilterMode::Linear,
            ..wgpu::SamplerDescriptor::default()
        });
        let render = Self::create_pipeline(device, format, &layout);
        Self {
            device: device.clone(),
            queue: queue.clone(),
            format,
            render,
            layout,
            sampler,
            imported: None,
            pending: None,
            reconstruction_admissions: None,
            pending_reconstruction: None,
            copy_destinations: std::array::from_fn(|_| None),
            draws: DrawSlots::default(),
        }
    }

    fn create_pipeline(
        device: &wgpu::Device,
        format: wgpu::TextureFormat,
        layout: &wgpu::BindGroupLayout,
    ) -> wgpu::RenderPipeline {
        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("mmltk presentation shader"),
            source: sampling_shader(SHADER),
        });
        let pipeline_layout = device.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor {
            label: Some("mmltk presentation pipeline layout"),
            bind_group_layouts: &[Some(layout)],
            immediate_size: 0,
        });
        device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: Some("mmltk presentation pipeline"),
            layout: Some(&pipeline_layout),
            vertex: wgpu::VertexState {
                module: &shader,
                entry_point: Some("vs_main"),
                buffers: &[],
                compilation_options: wgpu::PipelineCompilationOptions::default(),
            },
            fragment: Some(wgpu::FragmentState {
                module: &shader,
                entry_point: Some("fs_main"),
                targets: &[Some(wgpu::ColorTargetState {
                    format,
                    blend: None,
                    write_mask: wgpu::ColorWrites::ALL,
                })],
                compilation_options: wgpu::PipelineCompilationOptions::default(),
            }),
            primitive: wgpu::PrimitiveState::default(),
            depth_stencil: None,
            multisample: wgpu::MultisampleState::default(),
            multiview_mask: None,
            cache: None,
        })
    }

    fn replace_pipelines(&mut self, device: &wgpu::Device, format: wgpu::TextureFormat) {
        self.render = Self::create_pipeline(device, format, &self.layout);
        self.format = format;
    }

    fn arm_pending_handoff_reconstruction(&mut self, requested: (u64, u64)) {
        if !crate::integration_control::reporting_enabled() {
            return;
        }
        let admissions = self
            .reconstruction_admissions
            .get_or_insert_with(|| std::collections::VecDeque::with_capacity(4));
        if admissions.contains(&requested) {
            return;
        }
        // Active, candidate, and the two retiring arenas bound live FD
        // identities. Repeated readiness/reuse edges are not new handoffs.
        if admissions.len() == 4 {
            admissions.pop_front();
        }
        admissions.push_back(requested);
        self.pending_reconstruction = None;
        let unavailable = |_reason: &str| {
            #[cfg(target_arch = "wasm32")]
            if surface_trace_enabled() {
                let completed = self
                    .imported
                    .as_ref()
                    .map_or(Surface::empty(), |imported| imported.image.surface);
                emit_surface_trace(&format!(
                    "{{\"event\":\"iced.renderer.reconstruction_unavailable\",\"reason\":\"{_reason}\",{}}}",
                    surface_trace_fields(completed, requested),
                ));
            }
        };
        let Some(imported) = self.imported.as_ref() else {
            unavailable("no-imported-image");
            return;
        };
        let completed = imported.image.surface;
        let probe = ((completed.high, completed.low), requested);
        if imported.image.completed.is_none() || probe.0 == probe.1 {
            unavailable(if imported.image.completed.is_none() {
                "no-completed-image"
            } else {
                "same-allocation"
            });
            return;
        }
        self.pending_reconstruction = Some(requested);
    }

    fn reconstruct_pending_handoff(&mut self, drawable: Surface) {
        let Some(requested) = self.pending_reconstruction.take() else {
            return;
        };
        if (drawable.high, drawable.low) == requested {
            return;
        }
        // Arm on the trusted FD notification, then reconstruct around the
        // image selected by ordinary draw preparation. A copy may finish
        // between admission and drawing; its newer publication remains the
        // actual fallback. Encoded draws retain their independent read owners.
        let device = self.device.clone();
        self.replace_pipelines(&device, self.format);
        let requested = Surface {
            high: requested.0,
            low: requested.1,
            ..Surface::empty()
        };
        trace_surface_request("renderer_reconstructed", drawable, requested, "");
    }
}

fn retained_draw_admitted(retained: Surface, requested: Surface, placement: Placement) -> bool {
    matches!(
        placement,
        Placement::GalleryGrid { .. } | Placement::FixedGrid { .. }
    ) || (retained.frame.is_some() && retained.frame == requested.frame)
        || retained.viewer_identity == requested.viewer_identity
}

impl SurfaceRenderer {
    fn submitted_draws<'a>(
        pending: &'a Option<Imported>,
        imported: &'a Option<Imported>,
        requested: Surface,
    ) -> impl Iterator<Item = (&'a Imported, &'a PendingImage)> {
        [pending, imported]
            .into_iter()
            .flatten()
            .filter_map(move |imported| {
                imported
                    .image
                    .submitted_draw(requested)
                    .map(|image| (imported, image))
            })
    }

    fn take_idle_retiring(&mut self) -> [Option<Imported>; 2] {
        let result = [&mut self.imported, &mut self.pending].map(|slot| {
            if slot.as_ref().is_some_and(|entry| entry.retiring) {
                Imported::take_idle(slot)
            } else {
                None
            }
        });
        if result.iter().any(Option::is_some) {
            self.prune_draws();
        }
        result
    }

    fn has_destination(&self, arena: (u64, u64)) -> bool {
        self.copy_destinations
            .iter()
            .flatten()
            .any(|owner| (owner.surface.high, owner.surface.low) == arena)
            || self
                .imported
                .iter()
                .chain(self.pending.iter())
                .any(|import| {
                    (import.image.surface.high, import.image.surface.low) == arena
                        && !import.retiring
                })
    }

    fn prepare_source(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        surface: Surface,
    ) -> Option<(&mut Imported, Option<std::sync::Arc<SampleRead>>)> {
        let imported = self
            .imported
            .iter_mut()
            .chain(self.pending.iter_mut())
            .find(|candidate| same_allocation(candidate.image.surface, surface))?;
        if imported.retiring {
            return Some((imported, None));
        }
        let mut change = imported.ensure_source(device, queue, surface);
        let acquired = change.acquired.take();
        Self::propagate_source_views(
            &mut self.draws.slots,
            device,
            &self.layout,
            &self.sampler,
            imported,
            change,
        );
        Some((imported, acquired))
    }

    fn propagate_source_views(
        draws: &mut [Option<PreparedDraw>],
        device: &wgpu::Device,
        layout: &wgpu::BindGroupLayout,
        sampler: &wgpu::Sampler,
        imported: &Imported,
        change: SourceViewChange,
    ) {
        if change.changed {
            // Displaced backing remains alive until every cached binding and
            // comparison view has been refreshed. It grants no sampling rights.
            for draw in draws
                .iter_mut()
                .flatten()
                .filter(|draw| same_allocation(draw.surface, imported.image.surface))
            {
                draw.bindings
                    .refresh_views(device, layout, sampler, &imported.views);
            }
        }
        drop(change.retired);
    }

    fn reconcile_sample(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        surface: Surface,
        placement: Placement,
    ) {
        if let Some((imported, acquired)) = self.prepare_source(device, queue, surface) {
            imported.reconcile_sample(surface, placement, acquired);
            return;
        }
        self.prepare(device, queue, surface, placement);
    }

    fn drawable<'a>(
        pending: &'a Option<Imported>,
        imported: &'a Option<Imported>,
        requested: Surface,
        placement: Placement,
    ) -> Option<(&'a Imported, Surface, &'a metadata::Content)> {
        if !requested.valid() {
            return None;
        }
        let (imported, surface, content) = if let Some((imported, pending)) =
            Self::submitted_draws(pending, imported, requested).next()
        {
            (imported, pending.surface, &pending.content)
        } else {
            let imported = imported.as_ref()?;
            (
                imported,
                imported.image.retained()?,
                &imported.image.content,
            )
        };
        retained_draw_admitted(surface, requested, placement)
            .then_some((imported, surface, content))
    }

    fn prepare_draw(
        &mut self,
        primitive: &Primitive,
        mut bounds: Rectangle,
        scale_factor: f32,
        transform: ViewTransform,
    ) -> Option<usize> {
        let mut placement = primitive.placement;
        let requested = primitive.surface;
        let (imported, mut surface, content) =
            Self::drawable(&self.pending, &self.imported, requested, placement)?;
        if primitive.role == Role::Annotation {
            surface.fit_revision = requested.fit_revision;
        }
        let gallery = content.gallery();
        if matches!(placement, Placement::GalleryGrid { .. }) {
            let snapshot = gallery?;
            bounds.y += gallery::row_offset(placement, &snapshot.metadata, bounds.width);
            placement = gallery::rebind(placement, &snapshot.metadata);
        }
        let Some(mut key) = geometry_key(surface, bounds, placement, transform) else {
            trace_image(
                "sample_draw_rejected",
                primitive.control_id,
                surface,
                requested,
                gallery.map(|value| value.metadata.as_ref()),
                Some((bounds, None)),
                0,
            );
            return None;
        };
        if let Placement::GalleryGrid { .. } = placement {
            let metadata = &gallery?.metadata;
            let sheet = gallery::Sheet::displayed(key.image, metadata, placement, scale_factor);
            key.visible = metadata.order.visibleindices.len() as u32;
            sheet.write_geometry(&mut key);
            key.card_rgba = primitive.card_rgba;
        }
        let (index, slot) = self.draws.claim(key);
        let mut bindings = if let Some(previous) = slot.take() {
            let mut bindings = previous.bindings;
            bindings.refresh_views(&self.device, &self.layout, &self.sampler, &imported.views);
            bindings.update_geometry(&self.queue, key);
            bindings
        } else {
            DrawBindings::new(
                &self.device,
                &self.queue,
                &self.layout,
                &self.sampler,
                &imported.views,
                key,
            )
        };
        bindings.sample(
            &self.device,
            &self.queue,
            &self.layout,
            &self.sampler,
            surface.frame?,
        );
        *slot = Some(PreparedDraw {
            surface,
            requested,
            bounds,
            scale_factor,
            placement,
            gallery: gallery
                .filter(|_| matches!(placement, Placement::GalleryGrid { .. }))
                .cloned(),
            bindings,
        });
        self.reconstruct_pending_handoff(surface);
        Some(index)
    }

    fn prepare(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        surface: Surface,
        placement: Placement,
    ) {
        if !surface.valid() {
            return;
        }

        // A sibling may request the completed fallback or a stale third
        // allocation. Neither request supersedes an authorized submitted image.
        let keep_candidate = self.pending.as_ref().is_some_and(|candidate| {
            !same_allocation(candidate.image.surface, surface)
                && candidate
                    .image
                    .pending_sample
                    .as_ref()
                    .is_some_and(PendingImage::authorized_for_draw)
        });
        if !keep_candidate
            && self
                .imported
                .as_ref()
                .is_some_and(|imported| same_allocation(imported.image.surface, surface))
        {
            self.discard_pending();
        }
        if let Some((imported, acquired)) = self.prepare_source(device, queue, surface) {
            imported.prepare(surface, placement, acquired);
            return;
        }
        if keep_candidate {
            return;
        }
        let Some(frame) = surface.frame else {
            return;
        };
        // A new import requires an unconsumed publication. An encoder's
        // surviving read on a retired destination cannot authorize another claim.
        if metadata::surface(frame).is_none() {
            return;
        }
        let Some(first_read) = SampleRead::acquire(frame) else {
            return;
        };
        let mut textures = [None, None];
        let texture_index = if frame.direct_sampling {
            frame.slot as usize
        } else {
            0
        };
        let existing = self
            .copy_destinations
            .iter()
            .flatten()
            .find(|owner| same_allocation(owner.surface, surface));
        let texture = if let Some(destination) = existing.filter(|_| !frame.direct_sampling) {
            destination
                .texture
                .as_ref()
                .expect("live copy destination")
                .clone()
        } else {
            trace_surface("texture_create", surface);
            #[cfg(target_arch = "wasm32")]
            record_workspace_resource(3);
            let label = first_read.0.texture_claim().to_string();
            let texture = device.create_texture(&wgpu::TextureDescriptor {
                label: Some(&label),
                size: wgpu::Extent3d {
                    width: surface.width,
                    height: surface.height,
                    depth_or_array_layers: if frame.direct_sampling { 1 } else { 2 },
                },
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format: wgpu::TextureFormat::Rgba8Unorm,
                usage: wgpu::TextureUsages::TEXTURE_BINDING,
                view_formats: &[],
            });
            let owner = ArenaTexture {
                surface,
                texture: Some(texture.clone()),
                lifetime: surface_trace_enabled()
                    .then(|| std::sync::Arc::new(ImportedTextureLifetime(surface))),
            };
            if frame.direct_sampling {
                trace_source_texture("source_texture_create", surface);
                textures[texture_index] = Some(std::sync::Arc::new(owner));
            } else {
                let slot = self
                    .copy_destinations
                    .iter_mut()
                    .find(|slot| slot.is_none())
                    .expect("Firefox bounds live compatibility destinations");
                *slot = Some(owner);
            }
            texture
        };
        let views = std::array::from_fn(|slot| {
            texture.create_view(&wgpu::TextureViewDescriptor {
                dimension: Some(wgpu::TextureViewDimension::D2),
                base_array_layer: if frame.direct_sampling {
                    0
                } else {
                    slot as u32
                },
                array_layer_count: Some(1),
                ..wgpu::TextureViewDescriptor::default()
            })
        });
        let mut pixel_trace = [None, None];
        pixel_trace[texture_index] =
            pixel_trace::PixelTrace::new(device, queue, &texture, surface).map(std::sync::Arc::new);
        let mut imported = Imported {
            retiring: false,
            image: ImagePublication {
                surface,
                pending_sample: None,
                completed: None,
                retained_read: None,
                content: metadata::Content::from_gallery(gallery::matching(surface.frame)),
                placement,
            },
            views,
            diagnostics: crate::integration_control::reporting_enabled()
                .then(DrawDiagnostics::default),
            pixel_trace,
            _arena: textures,
        };
        imported.sample(Some(first_read));
        self.discard_pending();
        self.pending = Some(imported);
    }

    fn prune_draws(&mut self) {
        // Leave holes in place. Iced may have already assigned the following
        // slots to other occurrences in this encoder.
        for slot in &mut self.draws.slots {
            if slot.as_ref().is_some_and(|draw| {
                ![&self.imported, &self.pending]
                    .into_iter()
                    .flatten()
                    .any(|imported| same_allocation(imported.image.surface, draw.surface))
            }) {
                *slot = None;
            }
        }
    }

    fn discard_pending(&mut self) {
        let Some(pending) = self.pending.take() else {
            return;
        };
        self.prune_draws();
        trace_surface(
            if pending.image.pending_sample.is_some() {
                "pending_sample_discarded"
            } else {
                "pending_discarded"
            },
            pending.image.surface,
        );
    }

    fn draw(
        &self,
        pass: &mut wgpu::RenderPass<'_>,
        clip: Rectangle<u32>,
        primitive: &Primitive,
        resources: &mut shader::Resources,
    ) {
        let control_id = primitive.control_id;
        let index = primitive.prepared_slot.load(Ordering::Relaxed);
        let Some(draw) = self.draws.slots.get(index).and_then(Option::as_ref) else {
            let requested = primitive.surface;
            if requested.valid() {
                trace_surface_request("sample_draw_missing", requested, requested, control_id);
            }
            return;
        };
        let bounds = draw.bounds;
        let image = draw.bindings.key.image;
        let frame = draw.surface.frame.expect("prepared completed image");
        let clip = Rectangle::from(clip);
        let Some(visible) = image.intersection(&clip) else {
            trace_draw("sample_draw_clipped", control_id, draw, clip, 0);
            return;
        };
        let Some(imported) =
            [&self.imported, &self.pending]
                .into_iter()
                .flatten()
                .find(|imported| {
                    imported.image.completed == Some(frame)
                        || imported
                            .image
                            .submitted_draw(draw.requested)
                            .is_some_and(|pending| pending.surface.frame == Some(frame))
                })
        else {
            trace_draw("sample_draw_rejected", control_id, draw, clip, 0);
            return;
        };
        let read = if imported.image.completed == Some(frame) {
            imported.image.retained_read.as_ref()
        } else {
            imported
                .image
                .pending_sample
                .as_ref()
                .and_then(|pending| pending.read.as_ref())
        };
        let Some(read) = read.filter(|read| read.0 == frame) else {
            return;
        };
        pass.set_viewport(
            visible.x,
            visible.y,
            visible.width,
            visible.height,
            0.0,
            1.0,
        );
        if draw.bindings.linear[frame.slot as usize] != metadata::sampling(frame).map(|_| frame) {
            return;
        }
        pass.set_pipeline(&self.render);
        pass.set_bind_group(0, Some(&draw.bindings.groups[frame.slot as usize]), &[]);
        pass.draw(0..3, 0..1);
        resources.retain(read.clone());
        resources.retain(draw.bindings.uniform_read.clone());
        #[cfg(target_arch = "wasm32")]
        if let Some(content) = metadata::prediction(frame)
            && let Some(image) = content.live_metadata()
            && frame.matches_content(&image.frame)
            && image.capture.identity.session != 0
        {
            resources.observe_canvas(
                mark_workspace_frame,
                image.capture.identity.session,
                image.frame.revision,
                frame.presentation_revision,
            );
        }
        #[cfg(target_arch = "wasm32")]
        if OBSERVE_SUBMISSIONS.with(std::cell::Cell::get) {
            let (run, sequence) = metadata::paired::<crate::generated::LiveImageMetadata>(frame)
                .map_or((0, 0), |image| {
                    (image.captureframe.session, image.captureframe.sequence)
                });
            resources.observe_submission(std::sync::Arc::new(move || {
                let [imports, uniforms, groups, textures] =
                    WORKSPACE_RESOURCES.with(std::cell::Cell::get);
                observed_workspace_product(
                    control_id,
                    frame.high,
                    frame.low,
                    frame.slot,
                    frame.source_high,
                    frame.source_low,
                    frame.content_session,
                    frame.content_sequence,
                    frame.presentation_revision,
                    run,
                    sequence,
                    imports,
                    uniforms,
                    groups,
                    textures,
                );
            }));
        }
        if let Some(observer) = &primitive.submission {
            resources.observe_submission(observer.clone());
        }
        let draw_identity = if surface_trace_enabled() {
            NEXT_DRAW_DIAGNOSTIC.fetch_add(1, Ordering::Relaxed)
        } else {
            0
        };
        #[cfg(target_arch = "wasm32")]
        if surface_trace_enabled() {
            let selected = draw.surface;
            let requested = draw.requested;
            // A fresh observer belongs to this primitive's exact encoder.
            // Unlike terminal callbacks, this runs synchronously after submit.
            resources.observe_submission(std::sync::Arc::new(move || {
                trace_draw_receipt(
                    "iced.surface.draw_submitted",
                    selected,
                    requested,
                    control_id,
                    draw_identity,
                    image,
                );
            }));
            // The closure carries exact immutable publication facts only. The
            // generic batch owns submission/abandonment, not application state.
            resources.observe_settlement(move |outcome| {
                trace_draw_receipt(
                    match outcome {
                        shader::Settlement::Submitted => "iced.frame.draw_settled",
                        shader::Settlement::Abandoned => "iced.frame.draw_abandoned",
                    },
                    selected,
                    requested,
                    control_id,
                    draw_identity,
                    image,
                )
            });
        }
        trace_surface_request(
            "sample_draw_selected",
            draw.surface,
            draw.requested,
            control_id,
        );
        trace_draw("draw_encoded", control_id, draw, clip, draw_identity);
        crate::integration_control::notify_driver_draw(
            control_id,
            frame.content_sequence,
            frame.presentation_revision,
        );
        record_drawn_image(
            draw.surface,
            draw.surface.content_region(),
            draw.placement,
            primitive.role,
        );
        if crate::integration_control::reporting_enabled() {
            crate::integration_control::record_probe_draw(
                control_id,
                draw.surface,
                draw.requested,
                bounds,
                image,
                clip,
                draw.scale_factor,
            );
            crate::integration_control::sample_boundary_pixels(
                draw.surface,
                control_id,
                image,
                clip,
                draw.gallery.as_ref().map(|entry| {
                    (
                        entry.metadata.as_ref(),
                        gallery::Sheet::displayed(
                            image,
                            &entry.metadata,
                            draw.placement,
                            draw.scale_factor,
                        ),
                    )
                }),
            );
            if let Some(gallery) = &draw.gallery {
                crate::integration_control::report_atlas_draw(
                    crate::integration_control::AtlasDraw {
                        surface: draw.surface,
                        featured: draw.placement.featured(),
                        snapshot: gallery.metadata.clone(),
                        bounds,
                        image,
                        clip,
                        scale: draw.scale_factor,
                    },
                    gallery::dark(),
                );
            }
            let (redraw, draw_count) =
                imported
                    .diagnostics
                    .as_ref()
                    .map_or((false, 0), |diagnostics| {
                        let previous = diagnostics
                            .drawn_revision
                            .swap(frame.presentation_revision, Ordering::Relaxed);
                        (
                            previous == frame.presentation_revision,
                            diagnostics.draw_count.fetch_add(1, Ordering::Relaxed) + 1,
                        )
                    });
            crate::integration_control::report_surface_draw(
                control_id,
                frame.presentation_revision,
                frame.content_sequence,
                redraw,
                frame.content_width,
                frame.content_height,
                draw_count,
                crate::integration_control::ViewerDraw {
                    crop: draw.surface.content_region(),
                    container: bounds,
                    image,
                    fit_revision: draw.surface.fit_revision,
                },
            );
            crate::integration_control::report_surface_geometry(
                control_id,
                frame.presentation_revision,
                frame.content_sequence,
                image,
            );
            if matches!(draw.placement, Placement::Contain | Placement::Fitted) {
                crate::integration_control::report_surface_container(
                    control_id,
                    frame.presentation_revision,
                    frame.content_sequence,
                    bounds,
                    frame.content_width,
                    frame.content_height,
                );
            }
            crate::integration_control::report_surface_scale(
                control_id,
                frame.presentation_revision,
                frame.content_sequence,
                draw.scale_factor,
            );
        }
    }
}

pub(crate) fn complete_sample(frame: FrameReady) {
    // A disposed publication's late copy receipt cannot resurrect its lease.
    let live = has_live_read(frame);
    let released = RELEASED_FRAMES.with(|receipts| {
        receipts.get().iter().flatten().any(|prior| {
            same_mailbox_slot(*prior, frame)
                && prior.presentation_revision >= frame.presentation_revision
        })
    });
    if released && !live {
        return;
    }
    COPY_RECEIPTS.with(|receipts| {
        let mut slots = receipts.get();
        remember_frame(&mut slots, frame);
        receipts.set(slots);
    });
    trace_frame("completion_received", frame);
    RENDERER.with(|renderer| {
        if let Some(renderer) = renderer.borrow_mut().as_mut() {
            for imported in [&mut renderer.imported, &mut renderer.pending]
                .into_iter()
                .flatten()
            {
                imported.image.complete(frame);
            }
        }
    });
}

pub(crate) fn discard_sample(frame: FrameReady) {
    let released = RENDERER.with_borrow_mut(|renderer| {
        let renderer = renderer.as_mut()?;
        let samples = [&mut renderer.imported, &mut renderer.pending].map(|slot| {
            slot.as_mut()
                .and_then(|imported| imported.image.discard(frame))
        });
        Some((samples, renderer.take_idle_retiring()))
    });
    drop(released);
}

pub(crate) fn reconcile_completed(surface: Surface, model: &crate::view_model::ApplicationModel) {
    let Some(frame) = surface.frame else {
        return;
    };
    authorize_draw(Some(frame));
    RENDERER.with(|renderer| {
        let mut renderer = renderer.borrow_mut();
        let Some(renderer) = renderer.as_mut() else {
            return;
        };
        // Acquire the submitted sample before Iced builds labels and layout.
        // Widget preparation remains the sole owner of view identity and geometry.
        let device = renderer.device.clone();
        let queue = renderer.queue.clone();
        let placement = gallery::matching(Some(frame))
            .as_ref()
            .map_or(Placement::Contain, |snapshot| {
                gallery::placement(&snapshot.metadata)
            });
        renderer.reconcile_sample(&device, &queue, surface, placement);
        for imported in [&mut renderer.imported, &mut renderer.pending]
            .into_iter()
            .flatten()
        {
            imported.image.reconcile_pending(frame, model);
        }
        if let Some(imported) = renderer.imported.as_mut()
            && imported.image.completed == Some(frame)
        {
            return;
        }
        if renderer
            .imported
            .as_mut()
            .is_some_and(|imported| imported.image.promote(frame, model))
        {
            return;
        }
        if renderer
            .pending
            .as_mut()
            .is_some_and(|pending| pending.image.promote(frame, model))
        {
            if renderer.imported.is_some() {
                trace_surface(
                    "sample_replacement",
                    renderer
                        .pending
                        .as_ref()
                        .expect("completed pending image")
                        .image
                        .surface,
                );
            }
            let retired = renderer.imported.take();
            renderer.imported = renderer.pending.take();
            renderer.prune_draws();
            drop(retired);
        }
    });
}

impl ImagePublication {
    pub(super) fn retire(&mut self) -> (Option<PendingImage>, Option<std::sync::Arc<SampleRead>>) {
        self.surface.frame = None;
        self.completed = None;
        self.content = metadata::Content::default();
        (self.pending_sample.take(), self.retained_read.take())
    }

    pub(super) fn reconcile_pending(
        &mut self,
        frame: FrameReady,
        _model: &crate::view_model::ApplicationModel,
    ) {
        if let Some(pending) = self
            .pending_sample
            .as_mut()
            .filter(|pending| pending.surface.frame == Some(frame))
        {
            pending.complete |= copy_completed(frame);
        }
    }

    pub(super) fn submitted_draw(&self, requested: Surface) -> Option<&PendingImage> {
        self.pending_sample.as_ref().filter(|pending| {
            pending.surface.frame == requested.frame
                && same_allocation(pending.surface, requested)
                && pending.authorized_for_draw()
        })
    }

    pub(super) fn explore_display(&self, requested: Surface) -> Option<ExploreDisplay> {
        if let Some(pending) = self.submitted_draw(requested) {
            return ExploreDisplay::paired(
                requested,
                pending.content.gallery(),
                pending.content.detail().as_ref(),
            );
        }
        let retained = self.retained()?;
        let surface = if retained.frame == requested.frame && same_allocation(retained, requested) {
            requested
        } else {
            retained
        };
        ExploreDisplay::paired(
            surface,
            self.content.gallery(),
            self.content.detail().as_ref(),
        )
    }

    pub(super) fn retained(&self) -> Option<Surface> {
        (self.completed.is_some() && self.completed == self.surface.frame).then_some(self.surface)
    }

    pub(super) fn complete(&mut self, frame: FrameReady) {
        if let Some(pending) = self.pending_sample.as_mut()
            && pending.surface.frame == Some(frame)
        {
            pending.complete = true;
        }
    }

    pub(super) fn discard(&mut self, frame: FrameReady) -> Option<PendingImage> {
        if self
            .pending_sample
            .as_ref()
            .is_some_and(|pending| pending.surface.frame == Some(frame))
        {
            self.pending_sample.take()
        } else {
            None
        }
    }

    pub(super) fn promote(
        &mut self,
        frame: FrameReady,
        _model: &crate::view_model::ApplicationModel,
    ) -> bool {
        let authorized = self
            .pending_sample
            .as_ref()
            .is_some_and(|pending| pending.view_ready);
        if !authorized
            || !self
                .pending_sample
                .as_ref()
                .is_some_and(|pending| pending.complete && pending.surface.frame == Some(frame))
        {
            return false;
        }
        let pending = self
            .pending_sample
            .take()
            .expect("matching completed sample");
        trace_surface("sample_promotion_started", pending.surface);
        self.surface = pending.surface;
        self.content = pending.content;
        self.placement = pending.placement;
        self.completed = Some(frame);
        self.retained_read = pending.read;
        trace_surface("sample_promoted", self.surface);
        true
    }
}

#[derive(Default)]
struct SourceViewChange {
    changed: bool,
    acquired: Option<std::sync::Arc<SampleRead>>,
    retired: Option<std::sync::Arc<ArenaTexture>>,
}

impl Imported {
    fn take_idle(slot: &mut Option<Self>) -> Option<Self> {
        let image = &slot.as_ref()?.image;
        if image.retained_read.is_none() && image.pending_sample.is_none() {
            slot.take()
        } else {
            None
        }
    }

    fn ensure_source(
        &mut self,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        surface: Surface,
    ) -> SourceViewChange {
        let Some(frame) = surface.frame.filter(|frame| frame.direct_sampling) else {
            return SourceViewChange::default();
        };
        let index = frame.slot as usize;
        let matches_source = |arena: &Option<std::sync::Arc<ArenaTexture>>| {
            arena.as_ref().is_some_and(|arena| {
                arena.surface.frame.is_some_and(|prior| {
                    prior.source_high == frame.source_high && prior.source_low == frame.source_low
                })
            })
        };
        if matches_source(&self._arena[index]) {
            return SourceViewChange::default();
        }
        // A stale widget can request an old direct source while another
        // occurrence still draws the publication occupying this mailbox slot.
        // Only a different physical slot can admit a second live read.
        if self
            .image
            .retained_read
            .iter()
            .chain(
                self.image
                    .pending_sample
                    .as_ref()
                    .and_then(|pending| pending.read.as_ref()),
            )
            .any(|read| same_mailbox_slot(read.0, frame) && read.0 != frame)
        {
            return SourceViewChange::default();
        }
        if let Some(existing) = self._arena.iter().position(matches_source) {
            // A direct source can return in either free mailbox slot. Both
            // bindings share its one texture and probe owner; explicit texture
            // destruction still waits for the final binding and actual readers.
            let changed = self.views[index] != self.views[existing];
            self.views[index] = self.views[existing].clone();
            self.pixel_trace[index] = self.pixel_trace[existing].clone();
            let arena = self._arena[existing].clone();
            return SourceViewChange {
                changed,
                retired: std::mem::replace(&mut self._arena[index], arena),
                acquired: None,
            };
        }
        let Some(read) = SampleRead::acquire(frame) else {
            return SourceViewChange::default();
        };
        #[cfg(target_arch = "wasm32")]
        record_workspace_resource(3);
        let label = read.0.texture_claim().to_string();
        let texture = device.create_texture(&wgpu::TextureDescriptor {
            label: Some(&label),
            size: wgpu::Extent3d {
                width: surface.width,
                height: surface.height,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING,
            view_formats: &[],
        });
        let view = texture.create_view(&wgpu::TextureViewDescriptor {
            dimension: Some(wgpu::TextureViewDimension::D2),
            array_layer_count: Some(1),
            ..wgpu::TextureViewDescriptor::default()
        });
        let changed = self.views[index] != view;
        self.views[index] = view;
        self.pixel_trace[index] =
            pixel_trace::PixelTrace::new(device, queue, &texture, surface).map(std::sync::Arc::new);
        let lifetime = self
            ._arena
            .iter()
            .flatten()
            .next()
            .expect("import owns a physical texture")
            .lifetime
            .clone();
        trace_source_texture("source_texture_create", surface);
        SourceViewChange {
            changed,
            acquired: Some(read),
            retired: self._arena[index].replace(std::sync::Arc::new(ArenaTexture {
                surface,
                texture: Some(texture),
                lifetime,
            })),
        }
    }

    fn reconcile_sample(
        &mut self,
        surface: Surface,
        placement: Placement,
        acquired: Option<std::sync::Arc<SampleRead>>,
    ) {
        let retained_surface = self.image.surface;
        let retained_content = self.image.content.clone();
        let retained_placement = self.image.placement;
        self.image.surface = surface;
        self.image.content = surface
            .frame
            .and_then(metadata::pending)
            .map_or_else(metadata::Content::default, |pending| pending.content);
        self.image.placement = placement;
        self.sample(acquired);
        self.image.surface = retained_surface;
        self.image.content = retained_content;
        self.image.placement = retained_placement;
    }

    fn prepare(
        &mut self,
        surface: Surface,
        placement: Placement,
        acquired: Option<std::sync::Arc<SampleRead>>,
    ) {
        let retained = self.image.surface;
        let retained_content = self.image.content.clone();
        let retained_placement = self.image.placement;
        self.image.content = surface
            .frame
            .and_then(metadata::pending)
            .map(|pending| pending.content)
            .unwrap_or_else(|| {
                if self.image.completed == surface.frame {
                    retained_content.clone()
                } else {
                    metadata::Content::default()
                }
            });
        self.image.placement = placement;
        self.image.surface = surface;
        self.sample(acquired);
        if let Some(pending) = self.image.pending_sample.as_mut()
            && pending.surface.frame == surface.frame
        {
            pending.surface = surface;
            pending.placement = placement;
        }
        if self.image.completed.is_some()
            && (self.image.completed != surface.frame
                || !retained_draw_admitted(retained, surface, placement))
        {
            self.image.content = retained_content;
            self.image.placement = retained_placement;
            self.image.surface = retained;
        }
    }

    fn sample(&mut self, acquired: Option<std::sync::Arc<SampleRead>>) {
        let Some(frame) = self.image.surface.frame else {
            return;
        };
        if self.image.completed == Some(frame)
            || self
                .image
                .pending_sample
                .as_ref()
                .is_some_and(|pending| pending.surface.frame == Some(frame))
        {
            return;
        }
        if matches!(self.image.placement, Placement::GalleryGrid { .. })
            && self.image.content.gallery().is_none()
        {
            trace_image(
                "sample_rejected",
                "",
                self.image.surface,
                self.image.surface,
                None,
                None,
                0,
            );
            notify_surface(Notification::SampleRejected(frame));
            return;
        }
        if frame.content_width == 0
            || frame.content_height == 0
            || frame.content_width > self.image.surface.width
            || frame.content_height > self.image.surface.height
        {
            retire_publication(frame);
            return;
        }
        let Some(borrow) = acquired.or_else(|| SampleRead::acquire(frame)) else {
            trace_image(
                "sample_unavailable",
                "",
                self.image.surface,
                self.image.surface,
                self.image
                    .content
                    .gallery()
                    .map(|value| value.metadata.as_ref()),
                None,
                0,
            );
            return;
        };
        let trace_index = if frame.direct_sampling {
            frame.slot as usize
        } else {
            0
        };
        if let Some(probe) = &self.pixel_trace[trace_index] {
            probe.sample(self.image.surface, borrow.clone());
        }
        let Some(mut acquired) = metadata::pending(frame) else {
            drop(borrow);
            notify_surface(Notification::SampleRejected(frame));
            return;
        };
        acquired.read = Some(borrow);
        acquired.surface = self.image.surface;
        acquired.complete = copy_completed(frame);
        self.image.placement = acquired.placement;
        self.image.pending_sample = Some(acquired);
        if surface_trace_enabled()
            && let Some(sample) = self.image.pending_sample.as_ref()
        {
            trace_image(
                "sample_acquired",
                "",
                sample.surface,
                self.image.surface,
                sample
                    .content
                    .gallery()
                    .map(|value| value.metadata.as_ref()),
                None,
                0,
            );
        }
    }
}

pub(crate) fn same_allocation(left: Surface, right: Surface) -> bool {
    left.high == right.high
        && left.low == right.low
        && left.width == right.width
        && left.height == right.height
}

fn mailbox_binding(frame: FrameReady) -> Option<usize> {
    let binding = frame
        .layer
        .checked_mul(MAILBOX_SLOTS)?
        .checked_add(frame.slot)?;
    (binding < 2).then_some(binding as usize)
}

fn bind_group(
    device: &wgpu::Device,
    layout: &wgpu::BindGroupLayout,
    sampler: &wgpu::Sampler,
    geometry: &wgpu::Buffer,
    view: &wgpu::TextureView,
    empty: &wgpu::Buffer,
    source: Option<&LinearBinding>,
) -> wgpu::BindGroup {
    #[cfg(target_arch = "wasm32")]
    record_workspace_resource(2);
    device.create_bind_group(&wgpu::BindGroupDescriptor {
        label: Some("mmltk presentation bind group"),
        layout,
        entries: &[
            wgpu::BindGroupEntry {
                binding: 0,
                resource: wgpu::BindingResource::TextureView(view),
            },
            wgpu::BindGroupEntry {
                binding: 1,
                resource: wgpu::BindingResource::Sampler(sampler),
            },
            wgpu::BindGroupEntry {
                binding: 2,
                resource: geometry.as_entire_binding(),
            },
            wgpu::BindGroupEntry {
                binding: 3,
                resource: source
                    .map_or(empty, |source| &source.pixels)
                    .as_entire_binding(),
            },
            wgpu::BindGroupEntry {
                binding: 4,
                resource: source
                    .map_or(empty, |source| &source.parameters)
                    .as_entire_binding(),
            },
        ],
    })
}

// One uniform for the entire draw, including an optional enlarged atlas cell.
const GEOMETRY_BYTES: usize = 80;

fn write_content_geometry(queue: &wgpu::Queue, geometry: &wgpu::Buffer, key: GeometryKey) {
    let mut bytes = [0_u8; GEOMETRY_BYTES];
    bytes[..4].copy_from_slice(&key.uv_scale[0].to_ne_bytes());
    bytes[4..8].copy_from_slice(&key.uv_scale[1].to_ne_bytes());
    bytes[8..12].copy_from_slice(&key.image.width.to_ne_bytes());
    bytes[12..16].copy_from_slice(&key.image.height.to_ne_bytes());
    bytes[16..20].copy_from_slice(&key.grid[0].to_ne_bytes());
    bytes[20..24].copy_from_slice(&key.grid[1].to_ne_bytes());
    bytes[24..28].copy_from_slice(&key.card_rgba.to_ne_bytes());
    bytes[28..32].copy_from_slice(&key.visible.to_ne_bytes());
    bytes[32..36].copy_from_slice(&key.uv_offset[0].to_ne_bytes());
    bytes[36..40].copy_from_slice(&key.uv_offset[1].to_ne_bytes());
    bytes[40..44].copy_from_slice(&key.image.x.to_ne_bytes());
    bytes[44..48].copy_from_slice(&key.image.y.to_ne_bytes());
    bytes[48..52].copy_from_slice(&key.atlas[0].to_ne_bytes());
    bytes[52..56].copy_from_slice(&key.atlas[1].to_ne_bytes());
    bytes[56..60].copy_from_slice(&key.inset.to_ne_bytes());
    bytes[60..64].copy_from_slice(&key.caption.to_ne_bytes());
    bytes[64..68].copy_from_slice(&key.featured_slot.to_ne_bytes());
    bytes[68..72].copy_from_slice(&key.strip_pitch.to_ne_bytes());
    bytes[72..76].copy_from_slice(&key.strip_y.to_ne_bytes());
    bytes[76..80].copy_from_slice(&key.focus_size.to_ne_bytes());
    queue.write_buffer(geometry, 0, &bytes);
}

pub(crate) fn release(frame: FrameReady) {
    if has_live_read(frame) {
        return;
    }
    take_publication(frame);
    if reserve_release(frame) {
        settle_sample(frame);
    } else {
        // A delayed offer may have staged exact metadata after its physical
        // release. Retire only that receipt, without issuing a second release.
        metadata::retire(frame);
    }
}

// Reserve the notification at transfer of custody, not at callback dispatch.
// A sample's shared read token then owns exactly one eventual notification.
fn reserve_release(frame: FrameReady) -> bool {
    RELEASED_FRAMES.with(|released| {
        let mut slots = released.get();
        if slots.iter().flatten().any(|prior| {
            same_mailbox_slot(*prior, frame)
                && prior.presentation_revision >= frame.presentation_revision
        }) {
            return false;
        }
        remember_frame(&mut slots, frame);
        released.set(slots);
        true
    })
}

#[cfg(target_arch = "wasm32")]
fn dispatch_release(frame: FrameReady) {
    trace_frame("sample_released", frame);
    let detail = wasm_bindgen::JsValue::from_str(&format!(
        "{:016x}{:016x}:{}:{}:{}:{}:{}",
        frame.high,
        frame.low,
        frame.layer,
        frame.slot,
        frame.content_session,
        frame.content_sequence,
        frame.presentation_revision,
    ));
    let init = web_sys::CustomEventInit::new();
    init.set_detail(&detail);
    if let Ok(event) = web_sys::CustomEvent::new_with_event_init_dict(RELEASE_EVENT, &init)
        && let Some(window) = web_sys::window()
    {
        let _ = window.dispatch_event(&event);
    }
}

#[cfg(all(not(target_arch = "wasm32"), not(test)))]
fn dispatch_release(_frame: FrameReady) {}

#[cfg(test)]
thread_local! {
    static TEST_RELEASES: std::cell::RefCell<Vec<FrameReady>> = const { std::cell::RefCell::new(Vec::new()) };
}

#[cfg(all(not(target_arch = "wasm32"), test))]
fn dispatch_release(frame: FrameReady) {
    TEST_RELEASES.with(|released| released.borrow_mut().push(frame));
}

#[cfg(test)]
pub(crate) struct TestRendererCleanup;

#[cfg(test)]
impl Drop for TestRendererCleanup {
    fn drop(&mut self) {
        // Construct before the local headless renderer so its stack ownership
        // drops first, including on assertion unwind. Retire the remaining GPU
        // owner while wgpu's thread-local state is still accessible.
        let renderer = RENDERER.with(|owner| owner.borrow_mut().take());
        // Queue settlement can invoke callbacks that reenter component state.
        drop(renderer);
    }
}

#[cfg(test)]
pub(crate) fn reset_test_releases() {
    metadata::reset();
    authorize_draw(None);
    BORROWS.with(|borrows| borrows.set([None; SAMPLE_CAPACITY]));
    ADMISSION_WAITING.set(false);
    RELEASED_FRAMES.with(|released| released.set([None; SAMPLE_CAPACITY]));
    LIVE_READS.with(|reads| *reads.borrow_mut() = [const { None }; SAMPLE_CAPACITY]);
    COPY_RECEIPTS.with(|receipts| receipts.set([None; SAMPLE_CAPACITY]));
    TEST_RELEASES.with(|released| released.borrow_mut().clear());
    clear_drawn_detail();
}

#[cfg(test)]
pub(crate) fn test_sample_read(frame: FrameReady) -> impl Drop {
    SampleRead::acquire(frame).expect("accepted physical publication")
}

#[cfg(test)]
pub(crate) fn test_releases() -> Vec<FrameReady> {
    TEST_RELEASES.with(|released| released.borrow().clone())
}

pub(super) fn sampling_shader(stage: &str) -> wgpu::ShaderSource<'static> {
    wgpu::ShaderSource::Wgsl(Cow::Owned(
        [SourceSampling::WGSL, SOURCE_PIXEL, stage].concat(),
    ))
}

const SOURCE_PIXEL: &str = r#"
@group(0) @binding(3) var<storage, read> source_words:array<u32>;
@group(0) @binding(4) var<uniform> sampling:SourceSampling;

fn channel(index:u32) -> f32 {
    if index>=sampling.src_bytes { return 0.0; }
    let address=sampling.src_offset+index;
    let word=source_words[address>>2u];
    return f32((word>>((address&3u)*8u))&255u)/255.0;
}
fn source_pixel(x:u32,y:u32) -> vec3<f32> {
    let planar=sampling.src_plane!=0u;
    let step=select(1u,sampling.src_plane,planar);
    let index=y*sampling.src_pitch+x*select(3u,1u,planar);
    let rgb=vec3<f32>(channel(index),channel(index+step),channel(index+2u*step));
    return select(rgb,rgb.bgr,sampling.src_swap!=0u);
}
"#;
const SHADER: &str = r#"
@group(0) @binding(0) var image: texture_2d<f32>;
@group(0) @binding(1) var image_sampler: sampler;
struct Geometry {
    uv_scale: vec2<f32>,
    draw_extent: vec2<f32>,
    grid: vec2<u32>,
    card_rgba: u32,
    visible: u32,
    uv_offset: vec2<f32>,
    image_origin: vec2<f32>,
    atlas: vec2<u32>,
    inset: f32,
    caption: f32,
    featured_slot: u32,
    strip_pitch: f32,
    strip_y: f32,
    focus_size: f32,
};
@group(0) @binding(2) var<uniform> geometry: Geometry;
fn sample_clean(uv:vec2<f32>) -> vec4<f32> {
    let extent=vec2<u32>(sampling.src_width,sampling.src_height)-vec2<u32>(1u);
    let center=clamp(uv*vec2<f32>(textureDimensions(image))-vec2<f32>(0.5),
                     vec2<f32>(0.0),vec2<f32>(extent));
    let left=vec2<u32>(floor(center));
    let right=min(left+vec2<u32>(1u),extent);
    let weight=fract(center);
    let top=mix(source_pixel(left.x,left.y),source_pixel(right.x,left.y),weight.x);
    let bottom=mix(source_pixel(left.x,right.y),source_pixel(right.x,right.y),weight.x);
    return vec4<f32>(mix(top,bottom,weight.y),1.0);
}

struct Output {
    @builtin(position) position: vec4<f32>,
    @location(0) uv: vec2<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> Output {
    let positions = array<vec2<f32>, 3>(
        vec2<f32>(-1.0, -1.0),
        vec2<f32>(3.0, -1.0),
        vec2<f32>(-1.0, 3.0)
    );
    let uv = array<vec2<f32>, 3>(
        vec2<f32>(0.0, 1.0),
        vec2<f32>(2.0, 1.0),
        vec2<f32>(0.0, -1.0)
    );
    return Output(vec4<f32>(positions[index], 0.0, 1.0), uv[index]);
}

@fragment
fn fs_main(input: Output) -> @location(0) vec4<f32> {
    let image_uv = (input.position.xy - geometry.image_origin) / geometry.draw_extent;
    let half_texel = vec2<f32>(0.5) / vec2<f32>(textureDimensions(image));
    var uv: vec2<f32>;
    if geometry.atlas.x != 0u {
        // Explore keeps a logical square pitch even when its CUDA storage
        // contains more rows. Never filter across a cell or the wrap seam.
        var pitch = geometry.draw_extent.x / f32(geometry.grid.x);
        var pos = input.position.xy - geometry.image_origin;
        var cell: vec2<u32>;
        var normalized: vec2<f32>;
        if geometry.strip_pitch > 0.0 && pos.y < geometry.strip_y {
            let area = vec2<f32>(geometry.draw_extent.x, geometry.strip_y);
            normalized = (pos - 0.5 * area) / geometry.focus_size + vec2<f32>(0.5);
            if any(normalized < vec2<f32>(0.0)) || any(normalized >= vec2<f32>(1.0)) ||
                geometry.featured_slot >= geometry.visible {
                discard;
            }
            cell = vec2<u32>(geometry.featured_slot, 0u);
        } else {
            if geometry.strip_pitch > 0.0 {
                pitch = geometry.strip_pitch;
                pos -= vec2<f32>(0.5 * (geometry.draw_extent.x - pitch * f32(geometry.grid.x)), geometry.strip_y);
            }
            cell = vec2<u32>(floor(pos / pitch));
            if any(pos < vec2<f32>(0.0)) || any(cell >= geometry.grid) ||
                cell.y * geometry.grid.x + cell.x >= geometry.visible {
                discard;
            }
            let local = pos - vec2<f32>(cell) * pitch;
            let radius = geometry.inset * 0.75;
            let corner = max(abs(local - vec2<f32>(pitch * 0.5))
                - vec2<f32>(pitch * 0.5 - geometry.inset - radius), vec2<f32>(0.0));
            if dot(corner, corner) > radius * radius {
                discard;
            }
            let side = pitch - 2.0 * geometry.inset - geometry.caption;
            let preview = local - vec2<f32>(geometry.inset + geometry.caption * 0.5, geometry.inset);
            if any(preview < vec2<f32>(0.0)) || any(preview >= vec2<f32>(side)) {
                return unpack4x8unorm(geometry.card_rgba);
            }
            normalized = preview / side;
        }
        let row = cell.y + geometry.atlas.y;
        let physical = vec2<u32>(cell.x, select(row, row - geometry.atlas.x, row >= geometry.atlas.x));
        let span = geometry.uv_scale / vec2<f32>(f32(geometry.grid.x), f32(geometry.atlas.x));
        let origin = geometry.uv_offset + vec2<f32>(physical) * span;
        uv = origin + clamp(normalized * span, half_texel, span - half_texel);
    } else {
        uv = clamp(geometry.uv_offset + image_uv * geometry.uv_scale,
            geometry.uv_offset + half_texel, geometry.uv_offset + geometry.uv_scale - half_texel);
    }
    var sampled:vec4<f32>;
    if sampling.src_bytes!=0u {
        sampled=sample_clean(uv);
    } else {
        sampled=textureSampleLevel(image,image_sampler,uv,0.0);
    }
    if geometry.atlas.x != 0u || geometry.grid.x == 0u || geometry.grid.y == 0u {
        return sampled;
    }
    let cell = geometry.draw_extent / vec2<f32>(geometry.grid);
    let pixel = image_uv * geometry.draw_extent;
    let boundary = round(pixel / cell) * cell;
    let outer_center = min(vec2<f32>(1.5), geometry.draw_extent * 0.5);
    let center = clamp(
        boundary + vec2<f32>(0.5),
        outer_center,
        geometry.draw_extent - outer_center
    );
    let line_pixel = abs(round(pixel - center));
    if line_pixel.x < 0.5 || line_pixel.y < 0.5 {
        return vec4<f32>(1.0, 1.0, 1.0, 1.0);
    }
    if line_pixel.x < 1.5 || line_pixel.y < 1.5 {
        return vec4<f32>(0.0, 0.0, 0.0, 1.0);
    }
    return sampled;
}
"#;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn arena_notifications_validate_the_complete_physical_identity() {
        assert_eq!(
            texture_claim::allocation_id("00000000000000010000000000000002"),
            Some((1, 2))
        );
        for invalid in [
            "",
            "1",
            "00000000000000000000000000000000",
            "0000000000000001000000000000000g",
            "000000000000000100000000000000020",
        ] {
            assert_eq!(texture_claim::allocation_id(invalid), None);
        }
    }

    fn paint_widget<Message>(
        renderer: &mut iced::Renderer,
        element: &crate::fluent_theme::Element<'_, Message>,
        tree: &iced::advanced::widget::Tree,
        node: &iced::advanced::layout::Node,
        bounds: &Rectangle,
    ) {
        element.as_widget().draw(
            tree,
            renderer,
            &crate::fluent_theme::app_theme(false),
            &iced::advanced::renderer::Style::default(),
            iced::advanced::Layout::new(node),
            mouse::Cursor::Unavailable,
            bounds,
        );
    }

    fn fixture_viewport(bounds: Rectangle, scale: f32) -> Viewport {
        let physical = bounds * scale;
        Viewport::with_physical_size(
            iced::Size::new(physical.width as u32, physical.height as u32),
            scale,
        )
    }

    fn draw_shader<Message: 'static>(
        renderer: &mut iced::Renderer,
        program: &Program<Message>,
        tree: &iced::advanced::widget::Tree,
        bounds: Rectangle,
    ) {
        use iced::advanced::{layout, renderer::Renderer as _};

        let element: crate::fluent_theme::Element<'_, Message> =
            iced::widget::shader(program).into();
        renderer.reset(bounds);
        paint_widget(
            renderer,
            &element,
            tree,
            &layout::Node::new(bounds.size()),
            &bounds,
        );
        let _ = renderer.screenshot(&fixture_viewport(bounds, 1.0), iced::Color::WHITE);
    }

    // Include the real Iced prepare/render encoder, its mixed UI layers and the
    // retained sample read. The two device timestamps exclude CPU readback.
    fn measure_iced_encoder(
        renderer: &mut iced::Renderer,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        format: wgpu::TextureFormat,
        viewport: &Viewport,
    ) {
        const FRAMES: u32 = 8;
        let target = device
            .create_texture(&wgpu::TextureDescriptor {
                label: Some("workspace measurement target"),
                size: wgpu::Extent3d {
                    width: viewport.physical_width(),
                    height: viewport.physical_height(),
                    depth_or_array_layers: 1,
                },
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format,
                usage: wgpu::TextureUsages::RENDER_ATTACHMENT,
                view_formats: &[],
            })
            .create_view(&Default::default());
        let timestamps = device
            .features()
            .contains(wgpu::Features::TIMESTAMP_QUERY_INSIDE_ENCODERS)
            .then(|| {
                device.create_query_set(&wgpu::QuerySetDescriptor {
                    label: Some("workspace encoder timestamps"),
                    ty: wgpu::QueryType::Timestamp,
                    count: FRAMES * 2,
                })
            });
        let mut cpu_ns = Vec::new();
        for frame in 0..FRAMES {
            let start = timestamps.as_ref().map(|timestamps| {
                let mut prefix = device.create_command_encoder(&Default::default());
                prefix.write_timestamp(timestamps, frame * 2);
                prefix.finish()
            });
            let clock = std::time::Instant::now();
            let (mut encoder, submissions) =
                renderer.draw(Some(iced::Color::WHITE), &target, viewport);
            cpu_ns.push(clock.elapsed().as_nanos());
            if let Some(timestamps) = &timestamps {
                encoder.write_timestamp(timestamps, frame * 2 + 1);
            }
            renderer.finish();
            queue.submit(start.into_iter().chain([encoder.finish()]));
            submissions.submitted();
            renderer.recall();
        }
        let gpu_ns = timestamps.map(|timestamps| {
            let buffer = |usage| {
                device.create_buffer(&wgpu::BufferDescriptor {
                    label: Some("workspace encoder timestamp results"),
                    size: u64::from(FRAMES * 2) * 8,
                    usage,
                    mapped_at_creation: false,
                })
            };
            let resolved = buffer(wgpu::BufferUsages::QUERY_RESOLVE | wgpu::BufferUsages::COPY_SRC);
            let staging = buffer(wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ);
            let mut encoder = device.create_command_encoder(&Default::default());
            encoder.resolve_query_set(&timestamps, 0..FRAMES * 2, &resolved, 0);
            encoder.copy_buffer_to_buffer(&resolved, 0, &staging, 0, staging.size());
            let submission = queue.submit([encoder.finish()]);
            let slice = staging.slice(..);
            slice.map_async(wgpu::MapMode::Read, |result| {
                result.expect("map device timestamps")
            });
            device
                .poll(wgpu::PollType::Wait {
                    submission_index: Some(submission),
                    timeout: None,
                })
                .expect("read device timestamps");
            slice
                .get_mapped_range()
                .chunks_exact(16)
                .map(|pair| {
                    let start = u64::from_ne_bytes(pair[..8].try_into().unwrap());
                    let end = u64::from_ne_bytes(pair[8..].try_into().unwrap());
                    end.checked_sub(start).expect("ordered device timestamps") as f64
                        * f64::from(queue.get_timestamp_period())
                })
                .collect::<Vec<_>>()
        });
        eprintln!(
            "headless retained workspace scale={} iced_draw_cpu_ns={cpu_ns:?} gpu_encoder_span_ns={gpu_ns:?}",
            viewport.scale_factor()
        );
    }

    #[test]
    fn workspace_fps_observes_real_iced_gpu_submissions_and_retained_pixels() {
        use iced::advanced::{layout, renderer::Renderer as _, widget};
        reset_test_releases();
        initialize_diagnostics(false, false);
        crate::integration_control::initialize_reporting(false, false);
        let (model, frame) = crate::view_model::test_support::explore_presentation();
        assert!(accept_publication(frame));
        authorize_draw(Some(frame));
        complete_sample(frame);
        let surface = metadata::surface(frame).unwrap();
        let _renderer_cleanup = TestRendererCleanup;
        let mut renderer = iced::futures::executor::block_on(iced::Renderer::new_headless(
            Default::default(),
            wgpu::Features::TIMESTAMP_QUERY | wgpu::Features::TIMESTAMP_QUERY_INSIDE_ENCODERS,
        ))
        .expect("workspace FPS functional acceptance requires the container GPU backend");
        let bounds = Rectangle::new(Point::ORIGIN, iced::Size::new(128.0, 96.0));
        let viewport = Viewport::with_physical_size(iced::Size::new(128, 96), 1.0);
        let program = Program::<()> {
            live_capture: None,
            show_fps: true,
            input: None,
            local: None,
            publish: None,
            surface,
            placement: Placement::Contain,
            role: Role::Viewer,
            control_id: crate::view::workspace::STABLE_ID,
        };
        let atlas = Program {
            role: Role::Auxiliary,
            placement: Placement::FixedGrid {
                columns: 2,
                rows: 3,
            },
            ..program.clone()
        };
        let mut element: crate::fluent_theme::Element<'_, ()> =
            iced::widget::shader(program).width(128).height(96).into();
        let mut tree = widget::Tree::new(&element);
        tree.diff(element.as_widget_mut());
        draw_shader(&mut renderer, &atlas, &tree, bounds);
        assert!(drawn_detail().is_none());
        assert!(viewer_annotation_request().is_none());
        let node = layout::Node::new(bounds.size());
        let left = layout::Node::new(iced::Size::new(40.0, 30.0)).move_to(Point::new(5.25, 8.25));
        let right =
            layout::Node::new(iced::Size::new(48.0, 48.0)).move_to(Point::new(68.25, 40.25));
        let clipped = layout::Node::new(bounds.size()).move_to(Point::new(300.0, 300.0));
        let grid: crate::fluent_theme::Element<'_, ()> = iced::widget::shader(atlas.clone()).into();
        let start = iced::time::Instant::now();
        let sample = |tree: &mut widget::Tree, milliseconds| {
            let state = tree.state.downcast_mut::<WorkspaceViewport>();
            crate::workspace_fps::Meter::update(
                &mut state.fps,
                true,
                &Event::Window(iced::window::Event::RedrawRequested(
                    start + iced::time::Duration::from_millis(milliseconds),
                )),
            );
            state.fps.as_ref().unwrap().frames
        };
        assert_eq!(sample(&mut tree, 0), 0);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &grid, &tree, &left, &bounds);
        paint_widget(&mut renderer, &element, &tree, &clipped, &bounds);
        paint_widget(&mut renderer, &element, &tree, &right, &bounds);
        let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
        // The same control and meter paint a grid on the left and an ordinary
        // letterboxed viewer on the right. Iced skips the middle occurrence.
        let expect_rgb = |pixels: &[u8], x: usize, y: usize, rgb: [u8; 3]| {
            let i = (y * 128 + x) * 4;
            assert_eq!(pixels[i..i + 3], rgb, "pixel ({x}, {y})");
        };
        expect_rgb(&pixels, 15, 14, [0; 3]);
        expect_rgb(&pixels, 25, 14, [255; 3]); // White center grid line.
        expect_rgb(&pixels, 70, 45, [255; 3]); // Top letterbox.
        expect_rgb(&pixels, 70, 46, [0; 3]);
        expect_rgb(&pixels, 116, 52, [255; 3]);
        assert_eq!(sample(&mut tree, 500), 1);
        assert_eq!(
            viewer_annotation_request().unwrap().source,
            metadata::product(frame).unwrap(),
        );
        reconcile_completed(surface, &model);
        let (device, queue, format) = RENDERER.with(|owner| {
            let owner = owner.borrow();
            let owner = owner.as_ref().unwrap();
            (owner.device.clone(), owner.queue.clone(), owner.format)
        });
        let texture = device.create_texture(&wgpu::TextureDescriptor {
            label: Some("workspace FPS functional target"),
            size: wgpu::Extent3d {
                width: 128,
                height: 96,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format,
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::COPY_SRC,
            view_formats: &[],
        });
        let target = texture.create_view(&Default::default());
        let warmed_bindings = || {
            RENDERER.with_borrow(|owner| {
                owner
                    .as_ref()
                    .unwrap()
                    .draws
                    .slots
                    .iter()
                    .flatten()
                    .map(|draw| draw.bindings.groups.clone())
                    .collect::<Vec<_>>()
            })
        };
        let original_bindings = warmed_bindings();
        assert_eq!(original_bindings.len(), 3);
        let _ = renderer.present(Some(iced::Color::WHITE), format, &target, &viewport);
        assert_eq!(warmed_bindings(), original_bindings);
        assert_eq!(sample(&mut tree, 1000), 1);
        // Encoding the retained image and then abandoning the exact encoder
        // exercises physical custody without counting a queue submission.
        device
            .poll(wgpu::PollType::wait_indefinitely())
            .expect("settle submitted encoders");
        let read = RENDERER.with_borrow(|owner| {
            let image = &owner.as_ref().unwrap().imported.as_ref().unwrap().image;
            std::sync::Arc::downgrade(image.retained_read.as_ref().unwrap())
        });
        let installed_reads = read.strong_count();
        let (mut delayed, observers) = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
        let abandoned = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
        assert_eq!(read.strong_count(), installed_reads + 4);
        assert_eq!(warmed_bindings(), original_bindings);
        drop(original_bindings);
        for enabled in [false, true] {
            crate::integration_control::initialize_reporting(enabled, false);
            // Keep the exact encoded draw alive during pipeline reconstruction
            // for an FD-admitted arena with no image or page texture.
            let (retained, completed) = RENDERER.with(|owner| {
                let mut owner = owner.borrow_mut();
                let owner = owner.as_mut().unwrap();
                let imported = owner.imported.as_ref().unwrap();
                let retained = imported.image.retained_read.clone().unwrap();
                let completed = imported.image.completed;
                let requested = (surface.high, surface.low + 1);
                owner.arm_pending_handoff_reconstruction(requested);
                owner.arm_pending_handoff_reconstruction(requested);
                assert_eq!(owner.reconstruction_admissions.is_some(), enabled);
                assert_eq!(owner.pending_reconstruction, enabled.then_some(requested));
                if enabled {
                    assert_eq!(owner.reconstruction_admissions.as_ref().unwrap().len(), 1);
                }
                (retained, completed)
            });
            let reconstructed = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
            RENDERER.with_borrow(|owner| {
                let owner = owner.as_ref().unwrap();
                assert!(owner.pending_reconstruction.is_none());
                let imported = owner.imported.as_ref().unwrap();
                assert_eq!(imported.image.completed, completed);
                assert!(std::sync::Arc::ptr_eq(
                    imported.image.retained_read.as_ref().unwrap(),
                    &retained
                ));
                assert!(owner.pending.is_none());
                assert!(test_releases().is_empty());
            });
            drop(reconstructed);
        }
        crate::integration_control::initialize_reporting(false, false);
        RENDERER.with(|owner| {
            assert!(
                owner
                    .borrow()
                    .as_ref()
                    .unwrap()
                    .reconstruction_admissions
                    .is_none()
            )
        });
        drop(abandoned);
        assert_eq!(read.strong_count(), installed_reads + 2);
        renderer.reset(bounds);
        let rejected: crate::fluent_theme::Element<'_, ()> = iced::widget::shader(Program {
            placement: Placement::FixedGrid {
                columns: 3,
                rows: 3,
            },
            ..atlas.clone()
        })
        .into();
        // The first occurrence now needs a different uniform while its previous
        // grid is still encoded and unsubmitted. Reject the second (640 % 3).
        paint_widget(&mut renderer, &element, &tree, &left, &bounds);
        paint_widget(&mut renderer, &rejected, &tree, &right, &bounds);
        let replaced = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&replaced, 25, 14, [0; 3]);
        expect_rgb(&replaced, 70, 46, [255; 3]);
        assert_eq!(read.strong_count(), installed_reads + 2);

        // Submit the older encoder after the replacement. Its grid line and
        // interior must still use the exact original GPU-visible uniform bytes.
        let row_bytes = viewport.physical_width() * 4;
        let staging = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("deferred workspace encoder row"),
            size: u64::from(row_bytes),
            usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });
        delayed.copy_texture_to_buffer(
            wgpu::TexelCopyTextureInfo {
                origin: wgpu::Origin3d { x: 0, y: 14, z: 0 },
                ..texture.as_image_copy()
            },
            wgpu::TexelCopyBufferInfo {
                buffer: &staging,
                layout: Default::default(),
            },
            wgpu::Extent3d {
                width: viewport.physical_width(),
                height: 1,
                depth_or_array_layers: 1,
            },
        );
        renderer.finish();
        let submission = queue.submit([delayed.finish()]);
        observers.submitted();
        renderer.recall();
        let row = staging.slice(..);
        row.map_async(wgpu::MapMode::Read, |result| {
            result.expect("map deferred workspace row")
        });
        device
            .poll(wgpu::PollType::Wait {
                submission_index: Some(submission),
                timeout: None,
            })
            .expect("settle deferred workspace encoder");
        let mapped = row.get_mapped_range();
        let start_byte = 14 * row_bytes as usize;
        for (actual, original) in mapped
            .chunks_exact(4)
            .zip(pixels[start_byte..].chunks_exact(4))
        {
            assert_eq!(actual[..3], original[..3]);
        }
        drop(mapped);
        staging.unmap();
        assert_eq!(read.strong_count(), installed_reads);
        assert_eq!(sample(&mut tree, 1500), 2);
        renderer.reset(bounds);
        // A clipped second occurrence also leaves the visible first one intact.
        paint_widget(&mut renderer, &element, &tree, &left, &bounds);
        paint_widget(&mut renderer, &element, &tree, &clipped, &bounds);
        let single = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert_eq!(single, replaced);
        assert_eq!(sample(&mut tree, 2000), 1);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &element, &tree, &clipped, &bounds);
        let _ = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert_eq!(sample(&mut tree, 2500), 0);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &element, &tree, &node, &bounds);
        let _ = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert_eq!(sample(&mut tree, 3000), 1);

        // Exercise both painter orders in one primitive batch with the real MSAA plot.
        let lower = iced_plot::HLine::new(-0.75);
        let upper = iced_plot::HLine::new(0.75);
        let fill = iced_plot::Fill::new(lower.id, upper.id)
            .with_color(iced::Color::from_rgb(1.0, 0.0, 0.0));
        let chart = iced_plot::PlotWidgetBuilder::new()
            .with_x_lim(-1.0, 1.0)
            .with_y_lim(-1.0, 1.0)
            .without_grid()
            .add_hline(lower)
            .add_hline(upper)
            .add_fill(fill)
            .build()
            .unwrap();
        let plot: crate::fluent_theme::Element<'_, iced_plot::PlotUiMessage> =
            iced::widget::shader(&chart).into();
        let mut plot_tree = widget::Tree::new(&plot);
        let plot_node =
            layout::Node::new(iced::Size::new(84.0, 64.0)).move_to(Point::new(20.0, 15.0));
        let _ = shader::Program::update(
            &chart,
            plot_tree.state.downcast_mut(),
            &Event::Window(iced::window::Event::RedrawRequested(
                iced::time::Instant::now(),
            )),
            plot_node.bounds(),
            mouse::Cursor::Unavailable,
        );
        let draw_plot = |renderer: &mut iced::Renderer| {
            paint_widget(renderer, &plot, &plot_tree, &plot_node, &bounds);
        };
        let draw_workspace = |renderer: &mut iced::Renderer| {
            paint_widget(renderer, &element, &tree, &node, &bounds);
        };
        renderer.reset(bounds);
        draw_workspace(&mut renderer);
        let workspace_pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
        renderer.reset(bounds);
        draw_plot(&mut renderer);
        draw_workspace(&mut renderer);
        let workspace_on_top = renderer.screenshot(&viewport, iced::Color::WHITE);
        let interior = (47 * 128 + 62) * 4;
        assert_eq!(&workspace_on_top[interior..interior + 3], &[0, 0, 0]);
        assert_eq!(workspace_on_top, workspace_pixels);
        renderer.reset(bounds);
        draw_workspace(&mut renderer);
        draw_plot(&mut renderer);
        let plot_pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert_eq!(&plot_pixels[interior..interior + 4], &[255, 0, 0, 255]);
        for (i, (before, after)) in workspace_pixels
            .chunks_exact(4)
            .zip(plot_pixels.chunks_exact(4))
            .enumerate()
        {
            let point = Point::new((i % 128) as f32 + 0.5, (i / 128) as f32 + 0.5);
            if !plot_node.bounds().contains(point) {
                assert_eq!(before, after);
            }
        }

        // The 4:3 image is letterboxed into a translated square. Its fractional
        // top edge lies inside the layer clip. A later quad crosses that clip.
        let square = layout::Node::new(iced::Size::new(80.0, 80.0)).move_to(Point::new(5.25, 6.25));
        let clip = Rectangle::new(Point::new(11.25, 9.0), iced::Size::new(52.5, 58.75));
        let overlay = Rectangle::new(Point::new(58.0, 44.0), iced::Size::new(18.0, 8.0));
        renderer.reset(bounds);
        renderer.with_layer(clip, |renderer| {
            paint_widget(renderer, &element, &tree, &square, &bounds);
        });
        renderer.with_layer(bounds, |renderer| {
            renderer.fill_quad(
                iced::advanced::renderer::Quad {
                    bounds: overlay,
                    ..Default::default()
                },
                iced::Color::from_rgb(1.0, 0.0, 0.0),
            );
        });
        for scale in [1.0, 1.5] {
            let viewport = fixture_viewport(bounds, scale);
            let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
            let scissor = Rectangle::from((clip * scale).snap().unwrap());
            for (index, rgba) in pixels.chunks_exact(4).enumerate() {
                let width = viewport.physical_width() as usize;
                let physical =
                    Point::new((index % width) as f32 + 0.5, (index / width) as f32 + 0.5);
                let logical = Point::new(physical.x / scale, physical.y / scale);
                let expected = if overlay.contains(logical) {
                    [255, 0, 0]
                } else if scissor.contains(physical) && logical.y >= 16.25 && logical.y < 76.25 {
                    [0, 0, 0]
                } else {
                    [255, 255, 255]
                };
                assert_eq!(rgba[..3], expected, "scale {scale} pixel {physical:?}");
            }
            let input = &tree.state.downcast_ref::<WorkspaceViewport>().viewport;
            let sample_at = |x, y| {
                input.sample(
                    square.bounds(),
                    mouse::Cursor::Available(Point::new(x, y)),
                    surface,
                    Placement::Contain,
                    false,
                )
            };
            let hit = sample_at(35.25, 36.25).unwrap();
            assert_eq!((hit.content_x, hit.content_y), (240.0, 160.0));
            assert!(sample_at(35.25, 15.25).is_none());
            measure_iced_encoder(&mut renderer, &device, &queue, format, &viewport);
        }
        assert!(sample(&mut tree, 3500) > 0);
        renderer.reset(bounds);
        let letterbox = Rectangle::new(Point::new(10.0, 8.0), iced::Size::new(32.0, 6.0));
        renderer.with_layer(letterbox, |renderer| {
            paint_widget(renderer, &element, &tree, &square, &bounds)
        });
        let empty = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert!(empty.chunks_exact(4).all(|rgba| rgba[..3] == [255; 3]));
        assert_eq!(sample(&mut tree, 4000), 0);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &element, &tree, &node, &bounds);
        // Retiring the installed sample leaves zero prepared image draws. The
        // next real encoder still clears the visible workspace normally.
        retire_samples();
        let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert_eq!(
            &pixels[(40 * 128 + 34) * 4..(40 * 128 + 34) * 4 + 3],
            &[255; 3]
        );
        assert_eq!(sample(&mut tree, 4500), 0);
        assert_eq!(read.strong_count(), 0);
        assert_eq!(test_releases(), [frame]);

        let snapshot = &mut crate::generated::ExploreImageMetadata::fixture(
            model.explore.snapshot.as_ref().unwrap(),
            crate::view_model::test_support::visual_frame(
                crate::generated::PresentationSourceKind::Explore,
                frame.content_sequence,
            ),
        );
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.frame.revision += 1;
        snapshot.order.matchingcount = 14;
        snapshot.order.visibleindices = (8..14).collect();
        snapshot.gallery.slots = vec![true; 6];
        snapshot.viewport = crate::generated::ExploreViewport {
            columns: 4,
            rowcount: 2,
            firstrow: 2,
            extent: snapshot.frame.extent.clone(),
        };
        crate::view_model::test_support::gallery_image_layout(snapshot);
        snapshot.gallery.layout.roworigin = 2;
        let next = FrameReady {
            slot: 1,
            content_sequence: snapshot.frame.revision,
            presentation_revision: frame.presentation_revision + 1,
            ..frame
        };
        metadata::install_explore(next, snapshot);
        assert!(accept_publication(next));
        let surface = metadata::surface(next).unwrap();
        complete_sample(next);
        reconcile_completed(surface, &model);
        // Supply physical source rows just as Firefox would populate this slot.
        // Keep the ordinary prepared binding, shader, geometry and input path.
        use wgpu::util::DeviceExt as _;
        let source = [[255, 0, 0, 255], [0, 255, 0, 255], [0, 0, 255, 255]]
            .into_iter()
            .flat_map(|color| std::iter::repeat_n(color, 640 * 160))
            .flatten()
            .collect::<Vec<u8>>();
        let row_texture = wgpu::TextureDescriptor {
            label: Some("physical circular gallery rows"),
            size: wgpu::Extent3d {
                width: 640,
                height: 480,
                depth_or_array_layers: 1,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_SRC,
            view_formats: &[],
        };
        let texture =
            device.create_texture_with_data(&queue, &row_texture, Default::default(), &source);
        let destination = |label| {
            device.create_texture(&wgpu::TextureDescriptor {
                label: Some(label),
                size: wgpu::Extent3d {
                    depth_or_array_layers: MAILBOX_SLOTS,
                    ..row_texture.size
                },
                usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
                ..row_texture.clone()
            })
        };
        let populate = |destination: &wgpu::Texture, slot| {
            let mut copy = device.create_command_encoder(&Default::default());
            copy.copy_texture_to_texture(
                texture.as_image_copy(),
                wgpu::TexelCopyTextureInfo {
                    origin: wgpu::Origin3d {
                        z: slot,
                        ..Default::default()
                    },
                    ..destination.as_image_copy()
                },
                texture.size(),
            );
            queue.submit([copy.finish()]);
        };
        // The headless device uses ordinary GPU textures with the same two
        // physical layers as Firefox's compatibility import. Install them in
        // the production destination owner before drawing their first pixels.
        let install_destination = |surface: Surface, texture: &wgpu::Texture| {
            RENDERER.with_borrow_mut(|owner| {
                let owner = owner.as_mut().unwrap();
                let arena = owner
                    .copy_destinations
                    .iter_mut()
                    .flatten()
                    .find(|arena| same_allocation(arena.surface, surface))
                    .unwrap();
                let former = arena.texture.replace(texture.clone()).unwrap();
                let lifetime = std::sync::Arc::new(ImportedTextureLifetime(surface));
                let observed = std::sync::Arc::downgrade(&lifetime);
                arena.lifetime = Some(lifetime);
                let installed = owner
                    .imported
                    .iter_mut()
                    .chain(owner.pending.iter_mut())
                    .find(|entry| same_allocation(entry.image.surface, surface))
                    .unwrap();
                assert!(installed.pixel_trace.iter().all(Option::is_none));
                installed.views = std::array::from_fn(|slot| {
                    texture.create_view(&wgpu::TextureViewDescriptor {
                        dimension: Some(wgpu::TextureViewDimension::D2),
                        base_array_layer: slot as u32,
                        array_layer_count: Some(1),
                        ..Default::default()
                    })
                });
                former.destroy();
                observed
            })
        };
        let original = destination("retained gallery and successor");
        populate(&original, next.slot);
        let original_lifetime = install_destination(surface, &original);
        let placement = gallery::placement(&gallery::matching(Some(next)).unwrap().metadata);
        let gallery: crate::fluent_theme::Element<'_, ()> = iced::widget::shader(Program {
            surface,
            placement,
            ..atlas.clone()
        })
        .into();
        renderer.reset(bounds);
        renderer.with_layer(clip, |renderer| {
            paint_widget(renderer, &gallery, &tree, &square, &bounds);
        });
        let probe = |pixels: &[u8],
                     scale: f32,
                     width: u32,
                     point: Point,
                     placement: Placement,
                     color: [u8; 3]| {
            let index =
                ((point.y * scale) as usize * width as usize + (point.x * scale) as usize) * 4;
            assert_eq!(
                pixels[index..index + 3],
                color,
                "scale {scale} pixel {point:?}"
            );
            tree.state
                .downcast_ref::<WorkspaceViewport>()
                .viewport
                .sample(
                    square.bounds(),
                    mouse::Cursor::Available(point),
                    surface,
                    placement,
                    false,
                )
        };
        for scale in [1.0, 1.5] {
            let viewport = fixture_viewport(bounds, scale);
            let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
            for (y, source_y, color) in [(16.25, 80.0, [0, 0, 255]), (36.25, 240.0, [255, 0, 0])] {
                let point = Point::new(35.25, y);
                let sample = probe(
                    &pixels,
                    scale,
                    viewport.physical_width(),
                    point,
                    placement,
                    color,
                );
                let hit = sample.unwrap();
                assert_eq!((hit.content_x, hit.content_y), (240.0, source_y));
            }
            // The texture is fully populated even in the padded final row.
            // The two gutters and unused slot must leave the clear color untouched.
            for point in [
                Point::new(25.25, 16.25),
                Point::new(35.25, 26.25),
                Point::new(55.25, 36.25),
            ] {
                let sample = probe(
                    &pixels,
                    scale,
                    viewport.physical_width(),
                    point,
                    placement,
                    [255; 3],
                );
                assert!(sample.is_none());
            }
        }

        // The same circular source row must reach both projections, with
        // the same input coordinates even at a fractional scale.
        let original_layout = crate::studio::layout::active();
        for design in crate::studio::layout::choices().iter().filter(|item| {
            item.values
                .number(crate::studio::layout::Number::StripHeight)
                > 0.0
        }) {
            crate::studio::layout::activate(&design.key);
            let placement = gallery::project(snapshot, Some(9));
            let sheet = gallery::Sheet::displayed(square.bounds(), snapshot, placement, 1.0);
            let (cell, focus) = sheet.feature.unwrap();
            assert_eq!(cell, 1);
            let strip: crate::fluent_theme::Element<'_, ()> = iced::widget::shader(Program {
                surface,
                placement,
                ..atlas.clone()
            })
            .into();
            renderer.reset(bounds);
            paint_widget(&mut renderer, &strip, &tree, &square, &bounds);
            for scale in [1.0, 1.5] {
                let viewport = fixture_viewport(bounds, scale);
                let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
                for point in [focus.center(), sheet.preview(cell).center()] {
                    let sample = probe(
                        &pixels,
                        scale,
                        viewport.physical_width(),
                        point,
                        placement,
                        [0, 0, 255],
                    );
                    let hit = sample.unwrap();
                    assert!(
                        (hit.content_x - 240.0).abs() < 0.001
                            && (hit.content_y - 80.0).abs() < 0.001
                    );
                }
            }
        }
        crate::studio::layout::activate(&original_layout.key);

        let snapshot = &mut crate::generated::ExploreImageMetadata::fixture(
            model.explore.snapshot.as_ref().unwrap(),
            crate::view_model::test_support::visual_frame(
                crate::generated::PresentationSourceKind::Explore,
                frame.content_sequence,
            ),
        );
        snapshot.mode = crate::generated::ExploreMode::Detail;
        snapshot.frame.revision += 1;
        let detail_frame = FrameReady {
            slot: 0,
            content_sequence: snapshot.frame.revision,
            presentation_revision: next.presentation_revision + 1,
            ..next
        };
        metadata::install_explore(detail_frame, snapshot);
        let detail_widget = |surface, placement| -> crate::fluent_theme::Element<'static, ()> {
            iced::widget::shader(Program {
                surface,
                placement,
                role: Role::Viewer,
                ..atlas.clone()
            })
            .into()
        };
        // The router has acquired an independently allocated candidate B. Its
        // copy is submitted but not completed; the colored gallery A is still
        // the installed fallback. Each widget occurrence uses the same label.
        let candidate = FrameReady {
            low: next.low + 1,
            slot: 1,
            ..detail_frame
        };
        let copied = destination("submitted replacement detail");
        populate(&copied, candidate.slot);
        metadata::install_explore(candidate, snapshot);
        assert!(accept_publication(candidate));
        let requested = metadata::surface(candidate).unwrap();
        reconcile_completed(requested, &model);
        let candidate_claim = candidate.texture_claim();
        let candidate_lifetime = install_destination(requested, &copied);
        let (gallery_read, candidate_read) = RENDERER.with_borrow(|owner| {
            let owner = owner.as_ref().unwrap();
            let installed = &owner.imported.as_ref().unwrap().image;
            let candidate_import = owner.pending.as_ref().unwrap();
            let submitted = candidate_import.image.submitted_draw(requested).unwrap();
            assert_eq!(installed.completed, Some(next));
            assert!(!same_allocation(installed.surface, submitted.surface));
            assert!(!submitted.complete);
            (
                std::sync::Arc::downgrade(installed.retained_read.as_ref().unwrap()),
                std::sync::Arc::downgrade(submitted.read.as_ref().unwrap()),
            )
        });
        let candidate_widget = detail_widget(requested, Placement::Contain);
        let rejected_gallery = detail_widget(
            surface,
            Placement::FixedGrid {
                columns: 3,
                rows: 3,
            },
        );
        let stale_frame = FrameReady {
            low: candidate.low + 1,
            ..candidate
        };
        let stale_widget = detail_widget(
            Surface {
                low: stale_frame.low,
                frame: Some(stale_frame),
                ..requested
            },
            Placement::Contain,
        );
        let mut first_encoder = None;
        for (candidate_first, sibling, sibling_bounds, draws_gallery) in [
            (true, &gallery, &left, true),
            (false, &gallery, &left, true),
            (true, &rejected_gallery, &left, false),
            (true, &gallery, &clipped, false),
            (true, &stale_widget, &left, false),
        ] {
            renderer.reset(bounds);
            let mut pair = [(&candidate_widget, &right), (sibling, sibling_bounds)];
            if !candidate_first {
                pair.reverse();
            }
            for (widget, node) in pair {
                paint_widget(&mut renderer, widget, &tree, node, &bounds);
            }
            let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
            expect_rgb(
                &pixels,
                11,
                13,
                if draws_gallery { [0, 0, 255] } else { [255; 3] },
            );
            expect_rgb(&pixels, 70, 46, [255, 0, 0]);
            let before = (gallery_read.strong_count(), candidate_read.strong_count());
            let encoded = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
            assert_eq!(
                gallery_read.strong_count(),
                before.0 + usize::from(draws_gallery)
            );
            assert_eq!(candidate_read.strong_count(), before.1 + 1);
            if first_encoder.is_none() {
                first_encoder = Some(encoded);
            } else {
                drop(encoded);
                assert_eq!(
                    (gallery_read.strong_count(), candidate_read.strong_count()),
                    before
                );
            }
        }
        // B is still acquired. Its true physical Drop relinquishes the
        // destination, leaving both drawn layers and existing encoder reads
        // usable through their independent settlement.
        retire_destination((candidate.high, candidate.low));
        assert!(metadata::surface(candidate).is_some() && has_live_read(candidate));
        // A first create from this already-acquired read can reach the GPU
        // parent after its retirement edge. Check the parent's decision with
        // the observed physical receipt, including stale and second claims.
        let label = RENDERER.with_borrow(|state| {
            let read = state
                .as_ref()
                .unwrap()
                .pending
                .as_ref()
                .unwrap()
                .image
                .pending_sample
                .as_ref()
                .unwrap()
                .read
                .as_ref()
                .unwrap();
            read.0.texture_claim().to_string()
        });
        let claim: TextureClaim = label.parse().unwrap();
        assert!(claim.admits_first(false, false, Some(candidate_claim)));
        assert!(!claim.admits_first(true, false, Some(candidate_claim)));
        assert!(!claim.admits_first(false, true, Some(candidate_claim)));
        assert!(!claim.admits_first(false, false, None));
        for wrong in [
            TextureClaim {
                allocation: (claim.allocation.0, claim.allocation.1 + 1),
                ..claim
            },
            TextureClaim {
                slot: 1 - claim.slot,
                ..claim
            },
            TextureClaim {
                publication: claim.publication + 1,
                ..claim
            },
            TextureClaim {
                sequence: claim.sequence + 1,
                ..claim
            },
            TextureClaim {
                session: claim.session + 1,
                ..claim
            },
        ] {
            assert!(!wrong.admits_first(false, false, Some(candidate_claim)));
        }
        for malformed in [
            format!("{label}:1"),
            TextureClaim {
                slot: MAILBOX_SLOTS,
                ..claim
            }
            .to_string(),
            TextureClaim {
                layer: texture_claim::LAYERS,
                ..claim
            }
            .to_string(),
        ] {
            assert!(malformed.parse::<TextureClaim>().is_err());
        }
        assert!(RENDERER.with_borrow(|owner| {
            !owner
                .as_ref()
                .unwrap()
                .has_destination((candidate.high, candidate.low))
        }));
        renderer.reset(bounds);
        paint_widget(&mut renderer, &gallery, &tree, &left, &bounds);
        paint_widget(&mut renderer, &candidate_widget, &tree, &right, &bounds);
        let preserved = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&preserved, 11, 13, [0, 0, 255]);
        expect_rgb(&preserved, 70, 46, [255, 0, 0]);
        // Discarding B's publication cannot reacquire it from its encoder.
        retire_publication(candidate);
        discard_sample(candidate);
        reconcile_completed(surface, &model);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &candidate_widget, &tree, &right, &bounds);
        paint_widget(&mut renderer, &gallery, &tree, &left, &bounds);
        let withdrawn = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&withdrawn, 11, 13, [0, 0, 255]);
        expect_rgb(&withdrawn, 70, 46, [255; 3]);
        assert_eq!(
            (gallery_read.strong_count(), candidate_read.strong_count()),
            (2, 1)
        );
        let backing_awaits_read = || {
            RETIRED_TEXTURES.with_borrow(|retired| {
                retired
                    .iter()
                    .flatten()
                    .any(|entry| entry.surface == requested && entry.texture == copied)
            })
        };
        assert!(backing_awaits_read());
        drop(first_encoder.unwrap());
        assert!(!backing_awaits_read());
        assert!(!metadata::has_arena((candidate.high, candidate.low)));
        assert!(candidate_lifetime.upgrade().is_none());
        assert_eq!(
            (gallery_read.strong_count(), candidate_read.strong_count()),
            (1, 0)
        );
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == candidate)
                .count(),
            1
        );
        assert!(!test_releases().contains(&next));

        // Paint the retained gallery and the next submitted detail from separate
        // physical slots of the same arena with the same control label.
        assert!(accept_publication(detail_frame));
        authorize_draw(Some(detail_frame));
        let detail = detail_widget(metadata::surface(detail_frame).unwrap(), Placement::Contain);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &gallery, &tree, &left, &bounds);
        paint_widget(&mut renderer, &detail, &tree, &right, &bounds);
        let pair = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&pair, 11, 13, [0, 0, 255]);
        expect_rgb(&pair, 70, 46, [0; 3]);
        let pair = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
        withdraw_samples(Withdrawal {
            instance: 1,
            source: detail_frame.content_session,
            through: detail_frame.content_sequence,
        });
        assert!(retained_surface().is_none());
        assert!(drawn_detail().is_none());
        assert!(has_live_read(next) && has_live_read(detail_frame));
        renderer.reset(bounds);
        paint_widget(&mut renderer, &gallery, &tree, &left, &bounds);
        paint_widget(&mut renderer, &detail, &tree, &right, &bounds);
        let empty = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&empty, 11, 13, [255; 3]);
        expect_rgb(&empty, 70, 46, [255; 3]);
        drop(pair);
        assert!(!has_live_read(next) && !has_live_read(detail_frame));
        let original_is_owned = || {
            RENDERER.with_borrow(|owner| {
                owner
                    .as_ref()
                    .unwrap()
                    .copy_destinations
                    .iter()
                    .flatten()
                    .filter(|arena| {
                        same_allocation(arena.surface, surface)
                            && arena.texture.as_ref() == Some(&original)
                    })
                    .count()
                    == 1
            })
        };
        assert!(original_is_owned() && original_lifetime.upgrade().is_some());
        assert!(RENDERER.with_borrow(|owner| {
            let owner = owner.as_ref().unwrap();
            owner.imported.is_none() && owner.pending.is_none()
        }));

        // No publication owned the pixels during the empty draw. Populate
        // the next exact slot on the original destination after that interval.
        snapshot.frame.revision += 1;
        let successor = FrameReady {
            content_sequence: snapshot.frame.revision,
            presentation_revision: detail_frame.presentation_revision + 1,
            ..detail_frame
        };
        populate(&original, successor.slot);
        metadata::install_explore(successor, snapshot);
        assert!(accept_publication(successor));
        complete_sample(successor);
        let fresh = metadata::surface(successor).unwrap();
        reconcile_completed(fresh, &model);
        let fresh_widget = detail_widget(fresh, Placement::Contain);
        renderer.reset(bounds);
        paint_widget(&mut renderer, &fresh_widget, &tree, &right, &bounds);
        let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&pixels, 11, 13, [255; 3]);
        expect_rgb(&pixels, 70, 46, [255, 0, 0]);
        assert!(original_is_owned());
        assert_eq!(
            retained_surface().and_then(|surface| surface.frame),
            Some(successor)
        );
        let encoded = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
        // An unrelated receiver is now drawable while the previous Explore
        // sample remains physically owned by the encoder above.
        let mut annotation = crate::generated::AnnotationImageMetadata::fixture(
            model.annotation.snapshot.as_ref().unwrap(),
            snapshot.frame.clone(),
        );
        annotation.frame.source.kind = crate::generated::PresentationSourceKind::Annotation;
        let other = FrameReady {
            low: successor.low + 12,
            content_session: crate::generated::presentation_source_session(
                annotation.frame.source.kind,
            ),
            presentation_revision: successor.presentation_revision + 1,
            ..successor
        };
        metadata::install(
            other,
            other.content_width,
            other.content_height,
            other.presentation_revision,
            &metadata::encode(
                annotation.frame.clone(),
                metadata::encode_product(
                    crate::generated::ApplicationSystem::Annotation,
                    annotation,
                ),
                None,
            ),
        )
        .unwrap();
        assert!(accept_publication(other));
        complete_sample(other);
        let other_surface = metadata::surface(other).unwrap();
        reconcile_completed(other_surface, &model);
        let other_texture = destination("unrelated retained source");
        populate(&other_texture, other.slot);
        install_destination(other_surface, &other_texture);
        let other_widget = detail_widget(other_surface, Placement::Contain);
        withdraw_samples(Withdrawal {
            instance: 1,
            source: successor.content_session,
            through: successor.content_sequence,
        });
        retire_destination((fresh.high, fresh.low));
        assert!(!original_is_owned() && has_live_read(successor));
        assert!(original_lifetime.upgrade().is_some());
        renderer.reset(bounds);
        paint_widget(&mut renderer, &fresh_widget, &tree, &right, &bounds);
        let stopped = renderer.screenshot(&viewport, iced::Color::WHITE);
        assert!(stopped.chunks_exact(4).all(|rgba| rgba[..3] == [255; 3]));
        renderer.reset(bounds);
        paint_widget(&mut renderer, &other_widget, &tree, &right, &bounds);
        let unaffected = renderer.screenshot(&viewport, iced::Color::WHITE);
        expect_rgb(&unaffected, 70, 46, [255, 0, 0]);
        let unaffected_encoder = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
        assert_eq!(
            retained_surface().and_then(|surface| surface.frame),
            Some(other)
        );
        assert!(has_live_read(other) && has_live_read(successor));
        drop(unaffected_encoder);
        retire_samples();
        retire_destination((other.high, other.low));
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == other)
                .count(),
            1
        );
        drop(encoded);
        assert!(!has_live_read(successor));
        assert!(original_lifetime.upgrade().is_none());
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == successor)
                .count(),
            1
        );
        // The GPU parent may receive a queued direct texture create before
        // release, after release but before native settlement, or after Drop
        // while the encoded page read still owns its exact source and slot.
        for (index, slot) in [0, 1, 0, 1, 0, 1, 0].into_iter().enumerate() {
            snapshot.frame.revision += 1;
            let physical = FrameReady {
                high: fresh.high + if index >= 3 { 2 } else { 1 },
                low: fresh.low + 1,
                source_high: 91,
                source_low: 13,
                direct_sampling: true,
                slot,
                content_sequence: snapshot.frame.revision,
                presentation_revision: successor.presentation_revision + index as u64 + 1,
                ..successor
            };
            // The headless device cannot import a compositor FD. Supply
            // initialized GPU bytes directly to the real graphics pipeline.
            let typed = index >= 3;
            if typed {
                let planar = index >= 5;
                let swap = (index % 2) == 0;
                let (width, height) = (physical.content_width, physical.content_height);
                let row = width * if planar { 1 } else { 3 };
                let pitch = row + 7;
                let plane = if planar { pitch * height + 5 } else { 0 };
                let bytes = plane * 2 + (height - 1) * pitch + row;
                let range = (bytes + 9).next_multiple_of(4);
                let args = SourceSampling {
                    offset: 9,
                    pitch,
                    plane,
                    swap: u32::from(swap),
                    bytes,
                    width,
                    height,
                    range,
                };
                let mut envelope = Vec::new();
                args.encode(
                    &mut envelope,
                    SamplingIdentity {
                        tag: SAMPLING_TAG,
                        layer: physical.layer,
                        slot,
                        high: physical.high,
                        low: physical.low,
                        source_high: physical.source_high,
                        source_low: physical.source_low,
                        session: physical.content_session,
                        sequence: physical.content_sequence,
                        publication: physical.presentation_revision,
                        transfer: physical.presentation_revision,
                        generation: index as u64,
                        ..Default::default()
                    },
                    &metadata::encode(
                        snapshot.frame.clone(),
                        metadata::encode_product(
                            crate::generated::ApplicationSystem::Explore,
                            snapshot.clone(),
                        ),
                        None,
                    ),
                );
                metadata::install(
                    physical,
                    width,
                    height,
                    physical.presentation_revision,
                    &envelope,
                )
                .unwrap();
                metadata::select(physical);
                let mut input = vec![0x47u8; range as usize];
                for y in 0..height {
                    for x in 0..width {
                        for c in 0..3 {
                            let offset =
                                9 + y * pitch + if planar { c * plane + x } else { 3 * x + c };
                            let red = if swap { 2 } else { 0 };
                            input[offset as usize] = if c == red { 255 } else { 0 };
                        }
                    }
                }
                metadata::linear_binding(physical, |layout| {
                    let upload = |data: &[u8], usage| {
                        let buffer = device.create_buffer(&wgpu::BufferDescriptor {
                            label: Some("typed shader input"),
                            size: data.len() as u64,
                            usage: usage | wgpu::BufferUsages::COPY_DST,
                            mapped_at_creation: false,
                        });
                        queue.write_buffer(&buffer, 0, data);
                        buffer
                    };
                    LinearBinding {
                        pixels: upload(&input, wgpu::BufferUsages::STORAGE),
                        parameters: upload(&layout.wire_bytes(), wgpu::BufferUsages::UNIFORM),
                    }
                })
                .unwrap();
            } else {
                metadata::install_explore(physical, snapshot);
            }
            assert!(accept_publication(physical));
            let offered = metadata::surface(physical).unwrap();
            reconcile_completed(offered, &model);
            let direct = detail_widget(offered, Placement::Contain);
            renderer.reset(bounds);
            paint_widget(&mut renderer, &direct, &tree, &right, &bounds);
            let pixels = renderer.screenshot(&viewport, iced::Color::WHITE);
            expect_rgb(&pixels, 70, 46, if typed { [255, 0, 0] } else { [0; 3] });
            let encoder = renderer.draw(Some(iced::Color::WHITE), &target, &viewport);
            let (request, physical_receipt) = RENDERER.with_borrow(|owner| {
                let imported = owner.as_ref().unwrap().imported.as_ref().unwrap();
                let read = imported.image.retained_read.as_ref().unwrap();
                let backing = imported._arena[slot as usize].as_ref().unwrap();
                assert_eq!(backing.surface.frame, Some(physical));
                (
                    read.0.texture_claim(),
                    backing.surface.frame.unwrap().texture_claim(),
                )
            });
            let mut page = texture_claim::PageSlotClaim::Available;
            if index == 2 || index == 6 {
                retire_destination((physical.high, physical.low));
                assert!(has_live_read(physical));
            }
            for stale in [
                TextureClaim {
                    allocation: (physical.high, physical.low),
                    ..request
                },
                TextureClaim {
                    slot: 1 - slot,
                    ..request
                },
                TextureClaim {
                    publication: request.publication - 1,
                    ..request
                },
            ] {
                assert!(!page.reserve(stale, physical_receipt, false, false));
            }
            assert!(!page.reserve(request, physical_receipt, false, true));
            if index != 0 {
                assert!(page.reserve(request, physical_receipt, false, false));
                if index == 1 {
                    page.cancel_import();
                    assert!(page.reserve(request, physical_receipt, false, false));
                }
                assert!(!page.reserve(request, physical_receipt, false, false));
            }
            withdraw_samples(Withdrawal {
                instance: 1,
                source: physical.content_session,
                through: physical.content_sequence,
            });
            assert!(has_live_read(physical));
            assert!(!test_releases().contains(&physical));
            drop(encoder);
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == physical)
                    .count(),
                1
            );
            assert!(page.release());
            assert!(!page.release());
            // A delayed import failure or an unchanged native receipt cannot
            // reopen the page slot after its exact release reached the parent.
            page.cancel_import();
            assert!(!page.reserve(request, physical_receipt, false, false));
        }
        retained_view_bindings(&device, surface);
    }

    fn retained_view_bindings(device: &wgpu::Device, mut surface: Surface) {
        // Independent publication for the direct backing replacement cases.
        surface.high += 1;
        surface.frame.as_mut().unwrap().high = surface.high;
        let texture = device.create_texture(&wgpu::TextureDescriptor {
            label: Some("retained binding identity cases"),
            size: wgpu::Extent3d {
                width: 4,
                height: 4,
                depth_or_array_layers: 2,
            },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING,
            view_formats: &[],
        });
        let views = std::array::from_fn(|index| {
            texture.create_view(&wgpu::TextureViewDescriptor {
                dimension: Some(wgpu::TextureViewDimension::D2),
                base_array_layer: index as u32,
                array_layer_count: Some(1),
                ..Default::default()
            })
        });
        RENDERER.with(|owner| {
            let owner = owner.borrow();
            let owner = owner.as_ref().unwrap();
            let bounds = Rectangle::with_size(iced::Size::new(32.0, 32.0));
            let make_draw = |bounds, views: &[wgpu::TextureView; 2]| PreparedDraw {
                surface,
                requested: surface,
                bounds,
                scale_factor: 1.0,
                placement: Placement::Contain,
                gallery: None,
                bindings: DrawBindings::new(
                    device,
                    &owner.queue,
                    &owner.layout,
                    &owner.sampler,
                    views,
                    geometry_key(surface, bounds, Placement::Contain, ViewTransform::FIT).unwrap(),
                ),
            };
            let mut draw = make_draw(bounds, &views);
            assert_ne!(views[0], views[1]); // Distinct fallback layers.
            let bindings = &mut draw.bindings;
            let original = bindings.groups.clone();
            for revision in 0..3 {
                draw.surface.frame.as_mut().unwrap().presentation_revision += revision;
                bindings.refresh_views(device, &owner.layout, &owner.sampler, &views);
                assert_eq!(bindings.groups, original); // New publication, same views.
            }
            let replacement = texture.create_view(&wgpu::TextureViewDescriptor {
                dimension: Some(wgpu::TextureViewDimension::D2),
                array_layer_count: Some(1),
                ..Default::default()
            });
            let changed = [replacement.clone(), views[1].clone()];
            bindings.refresh_views(device, &owner.layout, &owner.sampler, &changed);
            assert_ne!(bindings.groups[0], original[0]); // Same publication, replaced view.
            assert_eq!(bindings.groups[1], original[1]);
            assert_eq!(bindings.views, changed);
            let before_alias = bindings.groups.clone();
            let aliased = [replacement.clone(), replacement];
            bindings.refresh_views(device, &owner.layout, &owner.sampler, &aliased);
            assert_eq!(bindings.groups[0], before_alias[0]);
            assert_ne!(bindings.groups[1], before_alias[1]);
            assert_eq!(bindings.views[0], bindings.views[1]);
            let before_geometry = bindings.groups.clone();
            draw.bounds.width *= 2.0;
            let resized =
                geometry_key(surface, draw.bounds, Placement::Contain, ViewTransform::FIT).unwrap();
            bindings.update_geometry(&owner.queue, resized);
            bindings.refresh_views(device, &owner.layout, &owner.sampler, &aliased);
            assert_eq!(bindings.groups, before_geometry);
            let second = make_draw(draw.bounds, &aliased);
            let second_groups = second.bindings.groups.clone();
            let mut draws = [Some(draw), None, Some(second)];
            let mut direct = surface;
            let frame = direct.frame.as_mut().unwrap();
            frame.direct_sampling = true;
            frame.slot = 0;
            frame.source_high = 1000;
            let mut imported = Imported {
                retiring: false,
                image: ImagePublication {
                    surface: direct,
                    pending_sample: None,
                    completed: None,
                    retained_read: None,
                    content: metadata::Content::default(),
                    placement: Placement::Contain,
                },
                views: views.clone(),
                diagnostics: None,
                pixel_trace: [None, None],
                _arena: [
                    Some(std::sync::Arc::new(ArenaTexture {
                        surface: direct,
                        texture: None,
                        lifetime: None,
                    })),
                    None,
                ],
            };
            // Deliberately different cached views expose an accidental scan on
            // an unchanged source: the bindings must remain untouched here.
            let unchanged = imported.ensure_source(device, &owner.queue, direct);
            assert!(!unchanged.changed && unchanged.retired.is_none());
            SurfaceRenderer::propagate_source_views(
                &mut draws,
                device,
                &owner.layout,
                &owner.sampler,
                &imported,
                unchanged,
            );
            assert_eq!(draws[0].as_ref().unwrap().bindings.groups, before_geometry);
            assert_eq!(draws[2].as_ref().unwrap().bindings.groups, second_groups);
            let fallback = imported.ensure_source(device, &owner.queue, surface);
            assert!(!fallback.changed && fallback.retired.is_none());

            let incumbent = direct.frame.unwrap();
            assert!(accept_publication(incumbent));
            imported.image.retained_read = Some(SampleRead::acquire(incumbent).unwrap());
            imported.image.completed = Some(incumbent);
            let stale = Surface {
                frame: Some(FrameReady {
                    source_high: incumbent.source_high + 1,
                    presentation_revision: incumbent.presentation_revision - 1,
                    ..incumbent
                }),
                ..direct
            };
            let denied = imported.ensure_source(device, &owner.queue, stale);
            assert!(!denied.changed && denied.retired.is_none());
            assert_eq!(imported.views, views);

            let mut incoming = direct;
            incoming.frame.as_mut().unwrap().slot = 1;
            incoming.frame.as_mut().unwrap().source_high += 1;
            assert!(accept_publication(incoming.frame.unwrap()));
            let inserted = imported.ensure_source(device, &owner.queue, incoming);
            assert!(inserted.changed && inserted.retired.is_none()); // Empty slot still changed.
            SurfaceRenderer::propagate_source_views(
                &mut draws,
                device,
                &owner.layout,
                &owner.sampler,
                &imported,
                inserted,
            );
            assert!(
                draws
                    .iter()
                    .flatten()
                    .all(|draw| draw.bindings.views == imported.views)
            );
            let predecessor = std::sync::Arc::downgrade(imported._arena[1].as_ref().unwrap());
            incoming.frame.as_mut().unwrap().source_high = direct.frame.unwrap().source_high;
            let alias = imported.ensure_source(device, &owner.queue, incoming);
            assert!(alias.changed && alias.retired.is_some());
            assert!(predecessor.upgrade().is_some());
            SurfaceRenderer::propagate_source_views(
                &mut draws,
                device,
                &owner.layout,
                &owner.sampler,
                &imported,
                alias,
            );
            assert!(
                draws
                    .iter()
                    .flatten()
                    .all(|draw| draw.bindings.views == imported.views)
            );
            assert_eq!(imported.views[0], imported.views[1]);
            assert!(predecessor.upgrade().is_none());
            let repeated = imported.ensure_source(device, &owner.queue, incoming);
            assert!(!repeated.changed && repeated.retired.is_none());
            incoming.frame.as_mut().unwrap().source_high += 2;
            incoming.frame.as_mut().unwrap().presentation_revision += 1;
            assert!(accept_publication(incoming.frame.unwrap()));
            let replaced = imported.ensure_source(device, &owner.queue, incoming);
            assert!(replaced.changed && replaced.retired.is_some());
            SurfaceRenderer::propagate_source_views(
                &mut draws,
                device,
                &owner.layout,
                &owner.sampler,
                &imported,
                replaced,
            );
            assert!(
                draws
                    .iter()
                    .flatten()
                    .all(|draw| draw.bindings.views == imported.views)
            );
            // Comparison views and bindings drop before their imported backing.
            drop(draws);
            drop(imported);
        });
        drop(views);
        texture.destroy();
    }

    #[test]
    fn paired_empty_gallery_replaces_detail_only_through_normal_read_custody() {
        for direct_sampling in [false, true] {
            for logical_first in [false, true] {
                reset_test_releases();
                let (mut model, mut old) = crate::view_model::test_support::explore_presentation();
                old.direct_sampling = direct_sampling;
                let original = crate::view_model::test_support::offered_explore();
                metadata::install_explore(old, &original);
                assert!(accept_publication(old));
                let initial = metadata::pending(old).unwrap();
                let held_encoder = SampleRead::acquire(old).unwrap();
                let mut image = ImagePublication {
                    surface: initial.surface,
                    completed: Some(old),
                    pending_sample: None,
                    retained_read: Some(held_encoder.clone()),
                    content: initial.content,
                    placement: initial.placement,
                };
                let mut empty = crate::view_model::test_support::offered_explore();
                empty.mode = crate::generated::ExploreMode::Gallery;
                empty.order.matchingcount = 0;
                empty.order.visibleindices.clear();
                empty.gallery.slots.clear();
                empty.viewport.columns = 4;
                empty.viewport.rowcount = 3;
                empty.viewport.firstrow = 0;
                empty.viewport.extent = empty.frame.extent.clone();
                crate::view_model::test_support::gallery_image_layout(&mut empty);
                empty.frame.revision += 1;
                let candidate = FrameReady {
                    content_sequence: empty.frame.revision,
                    presentation_revision: old.presentation_revision + 1,
                    slot: 1,
                    ..old
                };
                let mut control = model.explore.snapshot.clone().unwrap();
                control.mode = empty.mode;
                control.order = empty.order.clone();
                control.gallery = empty.gallery.clone();
                control.viewport = empty.viewport.clone();
                if logical_first {
                    model.explore.snapshot = Some(control.clone());
                }
                assert!(matches!(
                    image.explore_display(image.surface),
                    Some(ExploreDisplay::Detail(..))
                ));
                assert!(test_releases().is_empty());
                metadata::install_explore(candidate, &empty);
                assert!(accept_publication(candidate));
                let requested = metadata::surface(candidate).unwrap();
                let Some(ExploreDisplay::Gallery(shown, paired)) = explore_display(Some(requested))
                else {
                    panic!("accepted empty graphics must select gallery composition");
                };
                assert_eq!(shown.frame, Some(candidate));
                assert_eq!(paired.metadata.order.matchingcount, 0);
                if !logical_first {
                    model.explore.snapshot = Some(control);
                }
                let mut pending = metadata::pending(candidate).unwrap();
                pending.read = SampleRead::acquire(candidate);
                pending.complete = false;
                image.pending_sample = Some(pending);
                authorize_draw(Some(candidate));
                assert!(matches!(
                    image.explore_display(requested),
                    Some(ExploreDisplay::Gallery(..))
                ));
                image.complete(candidate);
                assert!(image.promote(candidate, &model));
                assert!(test_releases().is_empty());
                drop(held_encoder);
                assert_eq!(test_releases(), vec![old]);
                assert!(matches!(
                    image.explore_display(requested),
                    Some(ExploreDisplay::Gallery(..))
                ));
                drop(image.retire());
                assert_eq!(test_releases(), vec![old, candidate]);
            }
        }
    }

    #[test]
    fn malformed_detail_candidates_release_only_their_own_receipt() {
        for upscale in [false, true] {
            for invalid in 0..(if upscale { 10 } else { 8 }) {
                reset_test_releases();
                let (_model, old) = crate::view_model::test_support::explore_presentation();
                assert!(accept_publication(old));
                let initial = metadata::pending(old).unwrap();
                let image = ImagePublication {
                    surface: initial.surface,
                    completed: Some(old),
                    pending_sample: None,
                    retained_read: SampleRead::acquire(old),
                    content: initial.content,
                    placement: initial.placement,
                };
                let mut source = crate::view_model::test_support::offered_explore();
                match invalid {
                    0 => source.dataset.identity = 0,
                    1 => source.selectedimage = None,
                    2 => source.frame.content.width = 0,
                    3 => source.frame.content.height = 0,
                    4 => source.frame.content.x = source.frame.extent.width,
                    5 => source.frame.content.y = u32::MAX,
                    6 => source.frame.content.width = u32::MAX,
                    7 => {
                        if upscale {
                            source.mode = crate::generated::ExploreMode::Gallery;
                        } else {
                            source.frame.content.y = source.frame.extent.height;
                        }
                    }
                    _ => {}
                }
                let mut output = source.frame.clone();
                if invalid == 8 {
                    output.content.width = 0;
                }
                if invalid == 9 {
                    output.content.x = u32::MAX;
                }
                let (product, provenance) = if upscale {
                    output.source.kind = crate::generated::PresentationSourceKind::Upscale;
                    (
                        metadata::encode_product(
                            crate::generated::ApplicationSystem::Upscale,
                            crate::generated::UpscaleImageMetadata {
                                kernel: crate::generated::UpscaleKernel::Default,
                                frame: output.clone(),
                                preparedextent: source.frame.extent.clone(),
                                preparedcontent: source.frame.content.clone(),
                                input: source.frame.clone(),
                                scene: source.scene.clone(),
                            },
                        ),
                        Some(metadata::encode_product(
                            crate::generated::ApplicationSystem::Explore,
                            source,
                        )),
                    )
                } else {
                    (
                        metadata::encode_product(
                            crate::generated::ApplicationSystem::Explore,
                            source,
                        ),
                        None,
                    )
                };
                let candidate = FrameReady {
                    content_session: crate::generated::presentation_source_session(
                        output.source.kind,
                    ),
                    presentation_revision: old.presentation_revision + 1,
                    slot: 1,
                    ..old
                };
                let bytes = metadata::encode(output, product, provenance);
                assert!(
                    metadata::install(
                        candidate,
                        candidate.content_width,
                        candidate.content_height,
                        2,
                        &bytes
                    )
                    .is_err()
                );
                // The native-event decoder takes this exact path before publication acceptance.
                release(candidate);
                assert!(metadata::surface(candidate).is_none());
                assert!(matches!(
                    image.explore_display(image.surface),
                    Some(ExploreDisplay::Detail(..))
                ));
                assert_eq!(test_releases(), vec![candidate]);
                drop(image);
                assert_eq!(test_releases(), vec![candidate, old]);
            }
        }
    }

    #[test]
    fn detail_crop_choice_survives_independent_acknowledgements_and_retained_upscale() {
        for logical_first in [false, true] {
            reset_test_releases();
            let (model, physical) = crate::view_model::test_support::explore_presentation();
            let frame = crate::view_model::test_support::offered_explore().frame;
            let mut logical = model.explore.snapshot.unwrap();
            logical.detail.showoriginaldimensions = false;
            let captured = std::sync::Arc::new(crate::generated::ExploreImageMetadata::fixture(
                &logical,
                frame.clone(),
            ));
            let old = DetailContent::new(captured.clone(), None);
            let mut state = crate::view::explore::state::State::default();
            assert!(!state.detail_original(&old));
            state.choose_detail_original(true);
            state.submit_detail(true);
            assert!(state.detail_original(&old));
            state.settle_detail(true);
            logical.detail.showoriginaldimensions = true;
            let paired = DetailContent::new(
                std::sync::Arc::new(crate::generated::ExploreImageMetadata::fixture(
                    &logical,
                    frame.clone(),
                )),
                None,
            );
            if logical_first {
                state.rebase(Some(&logical), false);
            }
            assert!(state.detail_original(&old));
            assert!(state.detail_original(&paired));
            if !logical_first {
                state.rebase(Some(&logical), false);
            }
            assert!(state.detail_original(&paired));
            let mut output = old.frame().clone();
            output.source.kind = crate::generated::PresentationSourceKind::Upscale;
            let upscale = DetailContent::new(
                captured.clone(),
                Some(std::sync::Arc::new(
                    crate::generated::UpscaleImageMetadata {
                        kernel: crate::generated::UpscaleKernel::Default,
                        frame: output,
                        preparedextent: old.frame().extent.clone(),
                        preparedcontent: old.frame().content.clone(),
                        input: old.frame().clone(),
                        scene: captured.scene.clone(),
                    },
                )),
            );
            assert!(!upscale.original_dimensions());
            assert!(state.detail_original(&upscale));
            assert!(!captured.detail.showoriginaldimensions);
            // Transport restoration retains the accepted same-image choice.
            state.rebase(None, true);
            state.rebase(Some(&logical), true);
            assert!(state.detail_original(&upscale));
            let mut replacement = old.clone();
            std::sync::Arc::make_mut(&mut replacement.explore).selectedimage = Some(99);
            assert!(!state.detail_original(&replacement));
            state.choose_detail_original(true);
            state.submit_detail(true);
            state.settle_detail(true);
            state.choose_detail_original(false);
            state.submit_detail(false);
            state.settle_detail(false);
            assert!(state.detail_original(&replacement));
            state.choose_detail_original(false);
            state.rebase(None, true);
            state.rebase(Some(&logical), true); // Another logical image cannot settle this choice.
            assert!(state.detail_original(&replacement));
            state.choose_detail_original(false);
            state.submit_detail(false);
            let mut restored = logical.clone();
            restored.selectedimage = Some(99);
            restored.detail.showoriginaldimensions = false;
            state.rebase(None, true);
            state.rebase(Some(&restored), true); // Native commit survived a lost reply.
            assert!(!state.detail_original(&replacement));
            assert!(metadata::pending(physical).is_some());
        }
    }

    fn annotation_publication(
        revision: u64,
        slot: u32,
        recipe: u64,
        extent: (u32, u32),
        implicit_canvas: bool,
    ) -> (crate::generated::VisualFrame, Surface) {
        use crate::generated::{
            AnnotationImageMetadata, ApplicationSystem, PresentationSourceKind, VisualExtent,
            VisualRegion, presentation_source_session,
        };
        let mut frame = crate::view_model::test_support::visual_frame(
            PresentationSourceKind::Annotation,
            revision,
        );
        frame.extent = VisualExtent {
            width: extent.0,
            height: extent.1,
        };
        let (width, height) = if implicit_canvas { (0, 0) } else { extent };
        frame.content = VisualRegion {
            x: 0,
            y: 0,
            width,
            height,
        };
        frame.sourceextent = VisualExtent { width, height };
        let physical = FrameReady {
            slot,
            ..frame_ready(
                presentation_source_session(frame.source.kind),
                revision,
                revision,
                extent.0,
                extent.1,
            )
        };
        let bytes = metadata::encode(
            frame.clone(),
            metadata::encode_product(
                ApplicationSystem::Annotation,
                AnnotationImageMetadata {
                    frame: frame.clone(),
                    diagnostics: None,
                    assistrevision: recipe,
                    inputdocumentepoch: revision + 10,
                },
            ),
            None,
        );
        metadata::install(physical, 640, 480, 2, &bytes).unwrap();
        assert!(accept_publication(physical));
        (frame, metadata::surface(physical).unwrap())
    }

    #[test]
    fn annotation_shader_maps_native_input_to_the_visible_canvas_through_replacement() {
        use crate::generated::{PresentationSourceKind, WorkspaceMouseKind, WorkspacePoint};
        use iced::advanced::{renderer::Headless, widget};
        use iced::widget::shader::Program as _;

        reset_test_releases();
        initialize_diagnostics(false, false);
        crate::integration_control::initialize_reporting(false, false);
        let _cleanup = TestRendererCleanup;
        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("Annotation canvas requires the container GPU backend");
        let model = crate::view_model::test_support::bootstrapped();
        let (a, incumbent) = annotation_publication(1, 0, 7, (160, 80), true);
        let (connection, _capture) = crate::transport_connection::Connection::test_channel();
        let input = crate::workspace_input::Binding::default().for_source(
            PresentationSourceKind::Annotation,
            23,
            None,
        );
        input.set_connection(Some(connection.clone()));
        let mut program = Program {
            live_capture: None,
            show_fps: false,
            input: Some(input),
            surface: incumbent,
            publish: Some(|gesture, _| gesture),
            local: None,
            placement: Placement::Contain,
            role: Role::Annotation,
            control_id: crate::view::workspace::STABLE_ID,
        };
        let element: crate::fluent_theme::Element<'_, SurfaceGesture> =
            iced::widget::shader(program.clone()).into();
        let mut tree = widget::Tree::new(&element);
        let motion = |program: &Program<SurfaceGesture>,
                      tree: &mut widget::Tree,
                      bounds,
                      position,
                      x,
                      y,
                      epoch: Option<u64>| {
            connection.flush(|| 4, |_| Ok(())).unwrap();
            let gesture = program
                .update(
                    tree.state.downcast_mut(),
                    &Event::Mouse(mouse::Event::CursorMoved { position }),
                    bounds,
                    mouse::Cursor::Available(position),
                )
                .unwrap()
                .into_inner()
                .0
                .unwrap();
            assert_eq!((gesture.sample.content_x, gesture.sample.content_y), (x, y));
            let mut native = crate::workspace_input::record(
                WorkspaceMouseKind::Motion,
                Some(WorkspacePoint { x, y }),
            );
            native.source = PresentationSourceKind::Annotation;
            native.documentepoch = epoch.unwrap_or(0);
            native.peerepoch = 1;
            let mut last = Vec::new();
            connection
                .flush(
                    || 4,
                    |bytes| {
                        last = bytes.to_vec();
                        Ok(())
                    },
                )
                .unwrap();
            if epoch.is_none() {
                assert!(last.is_empty());
                return;
            }
            assert_eq!(
                last,
                crate::generated::encode_workspace_mouse(native)
                    .unwrap()
                    .encode()
                    .unwrap()
            );
        };
        let initial = Rectangle::with_size(iced::Size::new(100.0, 100.0));
        motion(
            &program,
            &mut tree,
            initial,
            Point::new(75.0, 50.0),
            120.0,
            40.0,
            None,
        );
        assert!(!annotation_draw_matches(&a, None));
        authorize_draw(incumbent.frame);
        complete_sample(incumbent.frame.unwrap());
        draw_shader(&mut renderer, &program, &tree, initial);
        reconcile_completed(incumbent, &model);
        assert!(annotation_draw_matches(&a, Some(7)));

        let (b, replacement) = annotation_publication(2, 1, 8, (80, 160), true);
        program.surface = replacement;
        let resized = Rectangle::with_size(iced::Size::new(200.0, 120.0));
        let position = Point::new(115.0, 60.0);
        draw_shader(&mut renderer, &program, &tree, resized);
        assert!(has_live_read(replacement.frame.unwrap()));
        motion(&program, &mut tree, resized, position, 92.0, 40.0, Some(11));
        let scroll = Event::Mouse(mouse::Event::WheelScrolled {
            delta: mouse::ScrollDelta::Pixels { x: 0.0, y: 500.0 },
        });
        let _ = program.update(
            tree.state.downcast_mut(),
            &scroll,
            resized,
            mouse::Cursor::Available(position),
        );
        draw_shader(&mut renderer, &program, &tree, resized);
        motion(&program, &mut tree, resized, position, 92.0, 40.0, Some(11));
        for event in [
            Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
                iced::keyboard::Modifiers::CTRL,
            )),
            scroll,
            Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
                iced::keyboard::Modifiers::empty(),
            )),
        ] {
            let _ = program.update(
                tree.state.downcast_mut(),
                &event,
                resized,
                mouse::Cursor::Available(position),
            );
        }
        draw_shader(&mut renderer, &program, &tree, resized);
        motion(&program, &mut tree, resized, position, 86.0, 40.0, Some(11));
        program.surface.fit_revision += 1;
        draw_shader(&mut renderer, &program, &tree, resized);
        assert_eq!(
            drawn_detail().unwrap().0.fit_revision,
            program.surface.fit_revision
        );
        motion(&program, &mut tree, resized, position, 92.0, 40.0, Some(11));

        authorize_draw(replacement.frame);
        assert!(drawing_fallback(incumbent, Placement::Contain));
        assert!(!drawing_fallback(Surface::empty(), Placement::Contain));
        motion(&program, &mut tree, resized, position, 92.0, 40.0, Some(11));
        assert!(annotation_draw_matches(&a, Some(7)));
        assert!(!annotation_draw_matches(&b, None));
        draw_shader(&mut renderer, &program, &tree, resized);
        assert!(annotation_draw_matches(&b, Some(8)));
        complete_sample(replacement.frame.unwrap());
        reconcile_completed(program.surface, &model);
        assert_eq!(retained_surface().unwrap().frame, replacement.frame);
        assert!(!drawing_fallback(replacement, Placement::Contain));
        motion(&program, &mut tree, resized, position, 60.0, 80.0, Some(12));

        // A completed replacement may promote at receipt handling, before the
        // next encoder runs. Only a pixel-dependent operation needs the old read.
        let mut shown = b;
        for (hold_read, revision, slot, extent, before, after) in [
            (false, 3, 0, (160, 80), (60.0, 80.0), (92.0, 40.0)),
            (true, 4, 1, (80, 160), (92.0, 40.0), (60.0, 80.0)),
        ] {
            let previous = program.surface.frame.unwrap();
            let independent = hold_read.then(|| {
                RENDERER.with_borrow(|renderer| {
                    let image = &renderer.as_ref().unwrap().imported.as_ref().unwrap().image;
                    image.retained_read.clone().unwrap()
                })
            });
            let (next, offered) = annotation_publication(revision, slot, 9, extent, true);
            program.surface = Surface {
                fit_revision: program.surface.fit_revision,
                ..offered
            };
            complete_sample(offered.frame.unwrap());
            reconcile_completed(program.surface, &model);
            assert_eq!(retained_surface().unwrap().frame, offered.frame);
            assert_eq!(has_live_read(previous), hold_read);
            assert_eq!(metadata::pending(previous).is_some(), hold_read);
            assert_eq!(annotation_draw_matches(&shown, None), hold_read);
            assert!(!annotation_draw_matches(&next, None));
            if !hold_read {
                // The producer can already reuse this slot while its old geometry
                // still describes the canvas. Pixel-dependent lookups must retire.
                invalidate_drawn_slot(FrameReady {
                    content_sequence: revision + 1,
                    presentation_revision: revision + 1,
                    ..previous
                });
                assert!(drawn_detail().is_none());
            }
            motion(
                &program,
                &mut tree,
                resized,
                position,
                before.0,
                before.1,
                Some(shown.revision + 10),
            );
            draw_shader(&mut renderer, &program, &tree, resized);
            motion(
                &program,
                &mut tree,
                resized,
                position,
                after.0,
                after.1,
                Some(next.revision + 10),
            );
            assert!(annotation_draw_matches(&next, Some(9)));
            assert!(!annotation_draw_matches(&shown, None));
            drop(independent);
            assert!(!has_live_read(previous));
            shown = next;
        }
        retire_samples();
        program.surface = incumbent;
        motion(&program, &mut tree, resized, position, 92.0, 40.0, None);
        assert!(!annotation_draw_matches(&shown, None));
    }

    #[test]
    fn assist_admission_follows_the_encoded_annotation_draw() {
        for implicit_canvas in [false, true] {
            reset_test_releases();
            let (a, shown_a) = annotation_publication(1, 0, 7, (640, 480), implicit_canvas);
            let _read_a = test_sample_read(shown_a.frame.unwrap());
            record_drawn_detail(shown_a, shown_a.content_region());
            let (b, shown_b) = annotation_publication(2, 1, 8, (640, 480), implicit_canvas);
            let read_b = test_sample_read(shown_b.frame.unwrap());
            assert!(annotation_draw_matches(&a, Some(7)));
            assert!(!annotation_draw_matches(&b, None));
            assert!(!annotation_draw_matches(&b, Some(8)));
            record_drawn_detail(shown_b, shown_b.content_region());
            assert!(!annotation_draw_matches(&a, None));
            assert!(annotation_draw_matches(&b, None));
            assert!(!annotation_draw_matches(&b, Some(7)));
            assert!(annotation_draw_matches(&b, Some(8)));
            if implicit_canvas {
                let cropped = Surface {
                    crop: Some([1, 0, b.extent.width - 1, b.extent.height]),
                    ..shown_b
                };
                record_drawn_detail(cropped, cropped.content_region());
                assert!(!annotation_draw_matches(&b, Some(8)));
                record_drawn_detail(shown_b, shown_b.content_region());
            }
            drop(read_b);
            assert!(!annotation_draw_matches(&b, Some(8)));
        }
    }

    #[test]
    fn drawn_detail_projection_classifies_only_exact_paired_crops() {
        for upscale in [false, true] {
            for original in [false, true] {
                reset_test_releases();
                let (_model, old) = crate::view_model::test_support::explore_presentation();
                let mut source = crate::view_model::test_support::offered_explore();
                source.detail.showoriginaldimensions = !original;
                source.frame.content = crate::generated::VisualRegion {
                    x: 8,
                    y: 4,
                    width: 320,
                    height: 240,
                };
                let mut product = source.frame.clone();
                let (encoded, provenance) = if upscale {
                    product.source.kind = crate::generated::PresentationSourceKind::Upscale;
                    product.extent.width *= 4;
                    product.extent.height *= 4;
                    product.content.x *= 4;
                    product.content.y *= 4;
                    product.content.width *= 4;
                    product.content.height *= 4;
                    (
                        metadata::encode_product(
                            crate::generated::ApplicationSystem::Upscale,
                            crate::generated::UpscaleImageMetadata {
                                kernel: crate::generated::UpscaleKernel::Default,
                                frame: product.clone(),
                                preparedextent: source.frame.extent.clone(),
                                preparedcontent: source.frame.content.clone(),
                                input: source.frame.clone(),
                                scene: source.scene.clone(),
                            },
                        ),
                        Some(metadata::encode_product(
                            crate::generated::ApplicationSystem::Explore,
                            source.clone(),
                        )),
                    )
                } else {
                    (
                        metadata::encode_product(
                            crate::generated::ApplicationSystem::Explore,
                            source.clone(),
                        ),
                        None,
                    )
                };
                let physical = FrameReady {
                    content_session: crate::generated::presentation_source_session(
                        product.source.kind,
                    ),
                    presentation_revision: old.presentation_revision + 1,
                    content_width: product.extent.width,
                    content_height: product.extent.height,
                    slot: 1,
                    ..old
                };
                let bytes = metadata::encode(product.clone(), encoded, provenance);
                metadata::install(
                    physical,
                    physical.content_width,
                    physical.content_height,
                    2,
                    &bytes,
                )
                .unwrap();
                let pending = metadata::pending(physical).unwrap();
                let detail = pending.content.detail().unwrap();
                let surface = detail.configure_surface(pending.surface, original, 1);
                let crop = surface.content_region();
                record_drawn_detail(surface, crop);
                let expected = surface.annotation_request(&product);
                assert_eq!(viewer_annotation_request(), Some(expected.clone()));
                let tile = Surface {
                    crop: Some([0, 0, 1, 1]),
                    ..surface
                };
                record_drawn_image(
                    tile,
                    tile.content_region(),
                    Placement::Contain,
                    Role::Auxiliary,
                );
                assert_eq!(drawn_detail(), Some((surface, crop)));
                if !original {
                    record_drawn_detail(
                        Surface {
                            crop: Some(crop),
                            ..surface
                        },
                        crop,
                    );
                    assert_eq!(viewer_annotation_request(), Some(expected.clone()));
                }
                for invalid in 0..5 {
                    let mut mixed = surface;
                    let mut recorded = crop;
                    match invalid {
                        0 => mixed.width += 1,
                        1 => mixed.viewer_identity = Some((999, 999)),
                        2 => mixed.frame.as_mut().unwrap().presentation_revision += 1,
                        3 => recorded[0] += 1,
                        _ => mixed.crop = Some([1, 1, 1, 1]),
                    }
                    record_drawn_detail(mixed, recorded);
                    assert!(viewer_annotation_request().is_none());
                }
                record_drawn_detail(surface, crop);
                metadata::retire(physical);
                assert!(viewer_annotation_request().is_none());
                assert!(
                    metadata::install(
                        physical,
                        physical.content_width,
                        physical.content_height,
                        2,
                        &bytes[..bytes.len() - 1]
                    )
                    .is_err()
                );
                assert!(viewer_annotation_request().is_none());
            }
        }
    }

    #[test]
    fn a_gallery_draw_cannot_supply_an_annotation_detail_source() {
        reset_test_releases();
        let (_, frame) = crate::view_model::test_support::explore_presentation();
        let mut snapshot = crate::view_model::test_support::offered_explore();
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.viewport.columns = 4;
        snapshot.viewport.extent = snapshot.frame.extent.clone();
        snapshot.viewport.rowcount = 3;
        snapshot.viewport.firstrow = 0;
        snapshot.gallery.slots.clear();
        snapshot.order.visibleindices.clear();
        crate::view_model::test_support::gallery_image_layout(&mut snapshot);
        metadata::install_explore(frame, &snapshot);
        let surface = Surface {
            viewer_identity: snapshot
                .selectedimage
                .map(|image| (snapshot.dataset.identity, u64::from(image))),
            ..metadata::surface(frame).unwrap()
        };
        record_drawn_detail(surface, surface.content_region());
        assert!(viewer_annotation_request().is_none());
    }

    #[test]
    fn detail_draws_require_paired_metadata_across_gallery_transitions_and_rejection() {
        for from_gallery in [false, true] {
            for metadata_first in [false, true] {
                for reject in [false, true] {
                    reset_test_releases();
                    let (model, old) = crate::view_model::test_support::explore_presentation();
                    let mut snapshot = crate::view_model::test_support::offered_explore();
                    snapshot.viewport.columns = 4;
                    snapshot.viewport.extent = snapshot.frame.extent.clone();
                    snapshot.viewport.rowcount = 3;
                    snapshot.viewport.firstrow = 0;
                    snapshot.gallery.slots.clear();
                    snapshot.order.visibleindices.clear();
                    crate::view_model::test_support::gallery_image_layout(&mut snapshot);
                    snapshot.mode = if from_gallery {
                        crate::generated::ExploreMode::Gallery
                    } else {
                        crate::generated::ExploreMode::Detail
                    };
                    metadata::install_explore(old, &snapshot);
                    assert!(accept_publication(old));
                    let initial = metadata::pending(old).unwrap();
                    let mut image = ImagePublication {
                        surface: initial.surface,
                        completed: Some(old),
                        pending_sample: None,
                        retained_read: SampleRead::acquire(old),
                        content: initial.content,
                        placement: initial.placement,
                    };
                    snapshot.mode = if from_gallery {
                        crate::generated::ExploreMode::Detail
                    } else {
                        crate::generated::ExploreMode::Gallery
                    };
                    snapshot.frame.revision += 1;
                    snapshot.frame.content.x = 7;
                    snapshot.frame.content.width -= 7;
                    let next = FrameReady {
                        content_sequence: snapshot.frame.revision,
                        presentation_revision: old.presentation_revision + 1,
                        slot: 1,
                        ..old
                    };
                    let requested = Surface {
                        frame: Some(next),
                        ..image.surface
                    };
                    if metadata_first {
                        metadata::install_explore(next, &snapshot);
                    }
                    // Neither an unclassified image nor metadata alone is a draw.
                    assert_eq!(
                        matches!(
                            image.explore_display(requested),
                            Some(ExploreDisplay::Detail(..))
                        ),
                        !from_gallery
                    );
                    if !metadata_first {
                        metadata::install_explore(next, &snapshot);
                    }
                    if reject {
                        metadata::retire(next);
                        assert_eq!(
                            matches!(
                                image.explore_display(requested),
                                Some(ExploreDisplay::Detail(..))
                            ),
                            !from_gallery
                        );
                        continue;
                    }
                    assert!(accept_publication(next));
                    let mut pending = metadata::pending(next).unwrap();
                    pending.read = SampleRead::acquire(next);
                    pending.complete = false;
                    image.pending_sample = Some(pending);
                    authorize_draw(Some(next));
                    let display = image.explore_display(requested).unwrap();
                    if let ExploreDisplay::Detail(shown, content) = display {
                        assert_eq!(shown.frame, Some(next));
                        let original = content.configure_surface(shown, true, 19);
                        let region = &content.frame().content;
                        assert_eq!(
                            original.crop,
                            Some([region.x, region.y, region.width, region.height])
                        );
                        assert_eq!(
                            original.viewer_identity,
                            content
                                .viewer_identity()
                                .map(|(dataset, image)| (dataset, u64::from(image)))
                        );
                        assert_eq!(original.fit_revision, 19);
                        assert_eq!(content.configure_surface(shown, false, 20).crop, None);
                    } else {
                        assert!(!from_gallery);
                    }
                    image.complete(next);
                    assert!(image.promote(next, &model));
                    assert_eq!(
                        matches!(
                            image.explore_display(requested),
                            Some(ExploreDisplay::Detail(..))
                        ),
                        from_gallery
                    );
                }
            }
        }
    }

    #[test]
    fn upscale_detail_crop_and_identity_follow_its_retained_source_projection() {
        reset_test_releases();
        let (_model, frame) = crate::view_model::test_support::explore_presentation();
        let mut source = crate::view_model::test_support::offered_explore();
        source.frame.content = crate::generated::VisualRegion {
            x: 2,
            y: 1,
            width: 8,
            height: 6,
        };
        let mut upscale_frame = source.frame.clone();
        upscale_frame.extent.width *= 4;
        upscale_frame.extent.height *= 4;
        upscale_frame.source.kind = crate::generated::PresentationSourceKind::Upscale;
        upscale_frame.revision += 1;
        upscale_frame.content = crate::generated::VisualRegion {
            x: 8,
            y: 4,
            width: 32,
            height: 24,
        };
        let upscale = crate::generated::UpscaleImageMetadata {
            kernel: crate::generated::UpscaleKernel::Default,
            frame: upscale_frame,
            preparedextent: source.frame.extent.clone(),
            preparedcontent: source.frame.content.clone(),
            input: source.frame.clone(),
            scene: source.scene.clone(),
        };
        let physical = FrameReady {
            content_session: crate::generated::presentation_source_session(
                upscale.frame.source.kind,
            ),
            content_sequence: upscale.frame.revision,
            content_width: upscale.frame.extent.width,
            content_height: upscale.frame.extent.height,
            presentation_revision: frame.presentation_revision + 1,
            slot: 1,
            ..frame
        };
        let bytes = metadata::encode(
            upscale.frame.clone(),
            metadata::encode_product(crate::generated::ApplicationSystem::Upscale, upscale),
            Some(metadata::encode_product(
                crate::generated::ApplicationSystem::Explore,
                source,
            )),
        );
        metadata::install(
            physical,
            physical.content_width,
            physical.content_height,
            2,
            &bytes,
        )
        .unwrap();
        let pending = metadata::pending(physical).unwrap();
        let detail = pending.content.detail().unwrap();
        let surface = pending.surface;
        assert!(physical.matches_content(detail.frame()));
        let configured = detail.configure_surface(surface, true, 2);
        assert_eq!(configured.crop, Some([8, 4, 32, 24]));
        assert_eq!(
            configured.viewer_identity,
            detail
                .viewer_identity()
                .map(|(dataset, image)| (dataset, u64::from(image)))
        );
        assert_eq!(
            detail.frame().source.kind,
            crate::generated::PresentationSourceKind::Upscale
        );
    }

    use crate::view_model::test_support::physical_frame as frame_ready;

    fn explore_frame_and_bytes() -> (FrameReady, Vec<u8>) {
        let (_, frame) = crate::view_model::test_support::explore_presentation();
        let snapshot = crate::view_model::test_support::offered_explore();
        let bytes = metadata::encode(
            snapshot.frame.clone(),
            metadata::encode_product(crate::generated::ApplicationSystem::Explore, snapshot),
            None,
        );
        (frame, bytes)
    }

    #[test]
    fn linear_samples_are_checked_and_retire_with_their_occupied_page() {
        reset_test_releases();
        let (mut frame, metadata) = explore_frame_and_bytes();
        metadata::retire(frame);
        frame.direct_sampling = true;
        let identity = SamplingIdentity {
            tag: SAMPLING_TAG,
            layer: frame.layer,
            slot: frame.slot,
            high: frame.high,
            low: frame.low,
            source_high: frame.source_high,
            source_low: frame.source_low,
            session: frame.content_session,
            sequence: frame.content_sequence,
            publication: frame.presentation_revision,
            transfer: 1,
            generation: 9,
            ..Default::default()
        };
        let packed = SourceSampling {
            offset: 7,
            pitch: 16,
            plane: 0,
            swap: 1,
            bytes: 44,
            width: 4,
            height: 3,
            range: 52,
        };
        let planar = SourceSampling {
            offset: 3,
            pitch: 6,
            plane: 16,
            swap: 0,
            bytes: 48,
            ..packed
        };
        for source in [packed, planar] {
            assert_eq!(source.checked(4, 3), Some(source));
            assert_eq!(source.binding_bytes(), 52);
            let mut bytes = Vec::new();
            source.encode(&mut bytes, identity, b"metadata");
            assert_eq!(
                SourceSampling::decode(
                    &bytes,
                    4,
                    3,
                    frame.texture_claim(),
                    (frame.high, frame.low),
                    1
                ),
                Some((Some(source), &b"metadata"[..]))
            );
            assert_eq!(
                SourceSampling::decode(
                    &bytes[..SAMPLING_ENVELOPE_BYTES - 1],
                    4,
                    3,
                    frame.texture_claim(),
                    (frame.high, frame.low),
                    1
                ),
                None
            );
            source.encode(
                &mut bytes,
                SamplingIdentity {
                    generation: 0,
                    ..identity
                },
                b"metadata",
            );
            assert_eq!(
                SourceSampling::decode(
                    &bytes,
                    4,
                    3,
                    frame.texture_claim(),
                    (frame.high, frame.low),
                    1
                ),
                None
            );
        }
        for invalid in [
            SourceSampling {
                pitch: 11,
                ..packed
            },
            SourceSampling {
                bytes: 43,
                ..packed
            },
            SourceSampling {
                plane: 15,
                ..planar
            },
            SourceSampling { swap: 2, ..planar },
            SourceSampling {
                offset: u32::MAX,
                ..packed
            },
            SourceSampling {
                range: 56,
                ..packed
            },
        ] {
            assert_eq!(invalid.checked(4, 3), None);
        }
        let pitch = frame.content_width * 3;
        let span = pitch * frame.content_height;
        let args = SourceSampling {
            offset: 0,
            pitch,
            plane: 0,
            swap: 1,
            bytes: span,
            width: frame.content_width,
            height: frame.content_height,
            range: span.next_multiple_of(4),
        };
        let mut bytes = Vec::new();
        args.encode(&mut bytes, identity, &metadata);
        assert!(metadata::install(frame, 640, 480, 2, &bytes).is_err());
        frame.direct_sampling = false;
        assert!(metadata::install(frame, 640, 480, 1, &bytes).is_err());
        frame.direct_sampling = true;
        metadata::install(frame, 640, 480, 1, &bytes).unwrap();
        assert_eq!(metadata::sampling(frame), Some(args));
        let other = FrameReady {
            presentation_revision: frame.presentation_revision + 1,
            ..frame
        };
        assert_eq!(metadata::sampling(other), None);
        metadata::retire(frame);
        assert_eq!(metadata::sampling(frame), None);
    }

    #[test]
    fn graphics_metadata_matches_exact_content_and_capacity() {
        reset_test_releases();
        let (frame, bytes) = explore_frame_and_bytes();
        for field in 0..4 {
            let mut changed = frame;
            match field {
                0 => changed.content_session += 1,
                1 => changed.content_sequence += 1,
                2 => changed.content_width += 1,
                _ => changed.content_height += 1,
            }
            assert!(metadata::install(changed, 4096, 4096, 1, &bytes).is_err());
        }
        assert!(metadata::install(frame, 1, 1, 1, &bytes).is_err());
        assert!(metadata::install(frame, 640, 480, 0, &bytes).is_err());
        assert!(metadata::install(frame, 640, 480, 1, &bytes[..bytes.len() - 1]).is_err());
        let mut trailing = bytes.clone();
        trailing.push(0);
        assert!(metadata::install(frame, 640, 480, 1, &trailing).is_err());
        assert!(metadata::pending(frame).is_some());
    }

    #[test]
    fn completed_predecessor_survives_every_metadata_and_copy_notification_order() {
        use crate::view_model::test_support::{annotation_object, explore_presentation};
        for replacement in [false, true] {
            for [
                domain_position,
                control_position,
                physical_position,
                copy_position,
            ] in crate::view_model::test_support::presentation_arrival_orders()
            {
                reset_test_releases();
                let (mut model, old) = explore_presentation();
                let previous = &mut crate::view_model::test_support::offered_explore();
                previous.dataset.identity = 9;
                previous.overlay.showlabels = true;
                previous.scene.categories = vec![crate::generated::ClassName {
                    value: "predecessor".into(),
                }];
                previous.scene.objects = vec![annotation_object(0)];
                metadata::install_explore(old, previous);
                let mut successor = previous.clone();
                successor.revision += 10;
                successor.frame.revision += 1;
                successor.scene.categories[0].value = "successor".into();
                successor.scene.objects[0].box_.first.x += 17.0;
                let next = FrameReady {
                    content_sequence: successor.frame.revision,
                    presentation_revision: old.presentation_revision + 1,
                    slot: 1,
                    low: old.low + u64::from(replacement),
                    ..old
                };
                assert!(accept_publication(old));
                let previous = metadata::pending(old).unwrap();
                let mut image = ImagePublication {
                    surface: previous.surface,
                    completed: Some(old),
                    pending_sample: None,
                    retained_read: SampleRead::acquire(old),
                    content: previous.content,
                    placement: previous.placement,
                };
                let mut copy_notified = false;
                for position in 0..4 {
                    if position == domain_position {
                        model.explore.snapshot.as_mut().unwrap().revision = successor.revision;
                    } else if position == control_position {
                        // No application observation is needed to consume a graphics receipt.
                        model.presentation = None;
                        model.peer_disconnected(crate::view_model::UiError::transport(
                            "independent FD graphics",
                        ));
                    } else if position == physical_position {
                        metadata::install_explore(next, &successor);
                        assert!(accept_publication(next));
                        let mut pending = metadata::pending(next).unwrap();
                        pending.read = SampleRead::acquire(next);
                        pending.complete = copy_notified;
                        image.pending_sample = Some(pending);
                    } else {
                        assert_eq!(position, copy_position);
                        complete_sample(next);
                        image.complete(next);
                        copy_notified = true;
                    }
                    let _ = image.promote(next, &model);
                    let promoted = copy_notified && position >= physical_position;
                    assert_eq!(image.completed, Some(if promoted { next } else { old }));
                    let meaning = image.content.detail().unwrap();
                    assert_eq!(
                        meaning.scene().categories[0].value,
                        if promoted { "successor" } else { "predecessor" }
                    );
                    assert_eq!(
                        meaning.scene().objects[0].box_.first.x,
                        successor.scene.objects[0].box_.first.x - if promoted { 0.0 } else { 17.0 }
                    );
                    assert_eq!(test_releases(), if promoted { vec![old] } else { vec![] });
                }
                model
                    .explore
                    .snapshot
                    .get_or_insert_with(crate::view_model::test_support::explore_snapshot)
                    .overlay
                    .showlabels = false;
                image.reconcile_pending(next, &model);
                assert!(
                    image
                        .content
                        .detail()
                        .as_ref()
                        .unwrap()
                        .overlay()
                        .showlabels
                );
                image.complete(next);
                assert!(!image.promote(next, &model));
                let obsolete = FrameReady {
                    presentation_revision: next.presentation_revision + 1,
                    slot: 0,
                    ..next
                };
                assert!(accept_publication(obsolete));
                let encoded_reader = SampleRead::acquire(obsolete).unwrap();
                let mut pending = metadata::pending(next).unwrap();
                pending.surface.frame = Some(obsolete);
                pending.read = Some(encoded_reader.clone());
                pending.complete = false;
                image.pending_sample = Some(pending);
                drop(image.discard(obsolete));
                retire_publication(obsolete);
                assert_eq!(test_releases(), vec![old]);
                drop(encoded_reader);
                image.complete(obsolete);
                assert!(!image.promote(obsolete, &model));
                assert_eq!(image.completed, Some(next));
                assert_eq!(test_releases(), vec![old, obsolete]);
                drop(image);
                assert_eq!(test_releases(), vec![old, obsolete, next]);
            }
        }
    }

    #[test]
    fn retained_detail_draw_requires_the_same_image_but_survives_pending_work() {
        let mut retained = surface_for_content_session(3);
        retained.viewer_identity = Some((9, 2));
        let mut pending = retained;
        pending.frame = None;
        assert!(retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
        pending.frame = retained.frame;
        pending.viewer_identity = Some((10, 3));
        assert!(retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
        pending.frame = None;
        pending.viewer_identity = retained.viewer_identity;
        pending.high += 1;
        assert!(retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
        pending.viewer_identity = Some((9, 3));
        assert!(!retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
        pending.viewer_identity = Some((10, 2));
        assert!(!retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
        pending.viewer_identity = None;
        assert!(!retained_draw_admitted(
            retained,
            pending,
            Placement::Contain
        ));
    }

    #[test]
    fn mailbox_pressure_retains_the_latest_arena_frame() {
        reset_test_releases();
        let mut mailbox = FrameMailbox::default();
        for revision in 1..=20 {
            let mut frame = frame_ready(1, revision, revision, 640, 480);
            frame.layer = 0;
            if let Some(displaced) = mailbox.push(frame) {
                release(displaced);
            }
        }
        let mut revisions = Vec::new();
        while let Some(frame) = mailbox.pop() {
            revisions.push(frame.presentation_revision);
        }
        revisions.sort_unstable();
        assert_eq!(revisions, vec![20]);
        assert_eq!(test_releases().len(), 19);
    }

    #[test]
    fn completed_notifications_coalesce_without_consuming_native_publications() {
        reset_test_releases();
        let old = frame_ready(1, 20, 20, 400, 400);
        let newest = frame_ready(1, 21, 21, 400, 500);
        let mut mailbox = FrameMailbox::default();
        mailbox.push(newest);
        mailbox.complete(old);
        mailbox.complete(newest);
        mailbox.complete(old);
        remember_rejection(&mut mailbox.rejected_sample, old);
        let malformed = frame_ready(1, 22, 22, 400, 500);
        remember_rejection(&mut mailbox.rejected_publication, malformed);
        assert!(
            matches!(mailbox.next_notification(), Some(Notification::Copied(frame)) if frame == newest)
        );
        assert!(
            matches!(mailbox.next_notification(), Some(Notification::Native(frame)) if frame == newest)
        );
        assert!(
            matches!(mailbox.next_notification(), Some(Notification::SampleRejected(frame)) if frame == old)
        );
        assert!(
            matches!(mailbox.next_notification(), Some(Notification::SampleRejected(frame)) if frame == malformed)
        );
        struct CountWake(AtomicU64);
        impl std::task::Wake for CountWake {
            fn wake(self: std::sync::Arc<Self>) {
                self.0.fetch_add(1, Ordering::Relaxed);
            }
        }
        let stream = std::rc::Rc::new(std::cell::RefCell::new(mailbox));
        let wake = std::rc::Rc::new(iced::futures::task::AtomicWaker::new());
        let calls = std::sync::Arc::new(CountWake(AtomicU64::new(0)));
        wake.register(&std::task::Waker::from(calls.clone()));
        COMPLETION_WAKE
            .with(|slot| *slot.borrow_mut() = Some((std::rc::Rc::downgrade(&stream), wake)));
        let (mut connection, _capture) = crate::transport_connection::Connection::test_channel();
        let physical = |socket: &mut crate::transport_connection::Connection, peer| {
            socket.canvas_presented(peer, 3, 7, 41, 91, 8, 92, 92, 1 << 8)
        };
        assert!(physical(&mut connection, 1));
        assert!(stream.borrow_mut().next_notification().is_none());
        let mut sent = 0;
        connection
            .flush(
                || 4,
                |_| {
                    sent += 1;
                    Ok(())
                },
            )
            .unwrap();
        assert_eq!(sent, 1);
        connection.close();
        let (mut replacement, _capture2) =
            crate::transport_connection::Connection::test_channel_with_epoch(2);
        assert!(!physical(&mut connection, 1));
        assert!(!physical(&mut replacement, 1));
        replacement
            .flush(|| 4, |_| panic!("obsolete physical feedback"))
            .unwrap();
        assert!(physical(&mut replacement, 2));
        replacement
            .flush(
                || 4,
                |_| {
                    sent += 1;
                    Ok(())
                },
            )
            .unwrap();
        assert_eq!(sent, 2);
        assert!(stream.borrow_mut().next_notification().is_none());
        assert_eq!(calls.0.load(Ordering::Relaxed), 0);
        notify_surface(Notification::Drawn);
        assert_eq!(calls.0.load(Ordering::Relaxed), 1);
        assert!(matches!(
            stream.borrow_mut().next_notification(),
            Some(Notification::Drawn)
        ));
        assert!(stream.borrow_mut().next_notification().is_none());
        COMPLETION_WAKE.with(|slot| *slot.borrow_mut() = None);
        drop(stream);
        assert!(test_releases().is_empty());
    }

    fn receive_graphics_bytes(
        pending: &std::cell::RefCell<FrameMailbox>,
        frame: FrameReady,
        bytes: &[u8],
    ) -> bool {
        receive_frame_offer(pending, frame, || {
            metadata::install(
                frame,
                frame.content_width,
                frame.content_height,
                frame.presentation_revision,
                bytes,
            )
            .is_ok()
        })
    }

    #[test]
    fn out_of_order_graphics_metadata_keeps_the_draw_and_retires_its_own_receipt() {
        reset_test_releases();
        let (old, bytes) = explore_frame_and_bytes();
        let current = FrameReady {
            presentation_revision: old.presentation_revision + 1,
            ..old
        };
        let queued = FrameReady {
            presentation_revision: current.presentation_revision + 1,
            slot: 1,
            ..old
        };
        let malformed = FrameReady {
            presentation_revision: queued.presentation_revision + 1,
            ..old
        };
        let pending = std::cell::RefCell::new(FrameMailbox::default());
        let offer = |frame, bytes: &[u8]| receive_graphics_bytes(&pending, frame, bytes);
        release(old);
        assert!(offer(current, &bytes));
        assert_eq!(pending.borrow_mut().pop(), Some(current));
        metadata::select(current);
        assert!(accept_publication(current));
        let read = SampleRead::acquire(current).unwrap();
        let surface = metadata::surface(current).unwrap();
        record_drawn_detail(surface, surface.content_region());
        assert!(offer(queued, &bytes));
        assert!(offer(old, &bytes));
        for duplicate in [current, queued] {
            assert!(!receive_frame_offer(&pending, duplicate, || {
                panic!("decoded an installed receipt")
            }));
        }
        assert_eq!(test_releases(), vec![old]);
        assert!(offer(malformed, &bytes[..bytes.len() - 1]));
        assert_eq!(drawn_detail().unwrap().0.frame, Some(current));
        assert!(metadata::pending(old).is_none());
        assert!(metadata::pending(malformed).is_none());
        assert!(metadata::selected_explore_publication(current).is_some());
        assert!(has_live_read(current));
        assert!(matches!(pending.borrow_mut().next_notification(),
            Some(Notification::Native(frame)) if frame == queued));
        assert!(matches!(pending.borrow_mut().next_notification(),
            Some(Notification::SampleRejected(frame)) if frame == malformed));
        assert!(pending.borrow_mut().next_notification().is_none());
        assert!(metadata::pending(queued).is_some());
        assert_eq!(test_releases(), vec![old, malformed]);
        drop(read);
        release(queued);
        assert_eq!(test_releases(), vec![old, malformed, current, queued]);
        reset_test_releases();
    }

    #[test]
    fn graphics_slot_reuse_invalidates_drawn_detail_in_both_layer_arrival_orders() {
        for newest_first in [false, true] {
            reset_test_releases();
            let (drawn, bytes) = explore_frame_and_bytes();
            let reused = FrameReady {
                presentation_revision: drawn.presentation_revision + 1,
                ..drawn
            };
            let newest = FrameReady {
                presentation_revision: reused.presentation_revision + 1,
                slot: 1,
                ..drawn
            };
            let pending = std::cell::RefCell::new(FrameMailbox::default());
            assert!(accept_publication(drawn));
            let read = SampleRead::acquire(drawn).unwrap();
            let surface = metadata::surface(drawn).unwrap();
            record_drawn_detail(surface, surface.content_region());

            let [first, second] = if newest_first {
                [newest, reused]
            } else {
                [reused, newest]
            };
            assert!(receive_graphics_bytes(&pending, first, &bytes));
            assert_eq!(
                drawn_detail().and_then(|(surface, _)| surface.frame),
                newest_first.then_some(drawn)
            );
            assert!(test_releases().is_empty());
            assert!(receive_graphics_bytes(&pending, second, &bytes));
            assert!(drawn_detail().is_none());
            assert_eq!(pending.borrow_mut().pop(), Some(newest));
            assert!(pending.borrow_mut().next_notification().is_none());
            assert!(metadata::pending(reused).is_none());
            let (_, selected) = metadata::selected_explore_publication(drawn).unwrap();
            assert_eq!(
                metadata::paired::<crate::generated::ExploreImageMetadata>(newest),
                Some(selected)
            );
            assert!(has_live_read(drawn));
            assert_eq!(test_releases(), vec![reused]);
            drop(read);
            release(newest);
            assert_eq!(test_releases(), vec![reused, drawn, newest]);
        }
    }

    #[test]
    fn stale_mailbox_metadata_cannot_release_an_active_sample() {
        reset_test_releases();
        let current = frame_ready(1, 10, 10, 640, 480);
        assert!(accept_publication(current));
        let read = SampleRead::acquire(current).unwrap();
        let mut mailbox = FrameMailbox::default();
        assert!(mailbox.push(current).is_none());
        assert!(mailbox.push(current).is_none());
        let newer = frame_ready(1, 11, 11, 640, 480);
        release(mailbox.push(newer).unwrap());
        assert!(test_releases().is_empty());
        assert_eq!(mailbox.pop(), Some(newer));
        drop(read);
        assert_eq!(test_releases(), vec![current]);
    }

    #[test]
    fn sample_retirement_invalidates_draws_but_preserves_independent_readers() {
        for direct_sampling in [false, true] {
            reset_test_releases();
            let (_, mut frame) = crate::view_model::test_support::explore_presentation();
            frame.direct_sampling = direct_sampling;
            assert!(accept_publication(frame));
            let read = SampleRead::acquire(frame).unwrap();
            let encoded = read.clone();
            let probe = read.clone();
            let surface = Surface {
                frame: Some(frame),
                ..surface_for_content_session(frame.content_session)
            };
            let next = FrameReady {
                slot: 1,
                presentation_revision: frame.presentation_revision + 1,
                content_sequence: frame.content_sequence + 1,
                ..frame
            };
            assert!(accept_publication(next));
            let pending_read = SampleRead::acquire(next).unwrap();
            let submitted = pending_read.clone();
            let pending_surface = Surface {
                frame: Some(next),
                ..surface
            };
            let mut image = ImagePublication {
                surface,
                pending_sample: Some(PendingImage {
                    read: Some(pending_read),
                    surface: pending_surface,
                    content: metadata::Content::default(),
                    placement: Placement::Contain,
                    complete: true,
                    view_ready: true,
                }),
                completed: Some(frame),
                retained_read: Some(read),
                content: metadata::Content::from_detail(
                    metadata::pending(frame).and_then(|image| image.content.detail()),
                ),
                placement: Placement::Contain,
            };
            DRAW_AUTHORIZATION.with(|authorization| {
                let mut authorization = authorization.borrow_mut();
                authorization.draw = Some(next);
            });
            let retired = image.retire();
            assert!(image.retained().is_none());
            assert!(image.submitted_draw(pending_surface).is_none());
            assert!(image.completed.is_none() && image.surface.frame.is_none());
            assert!(image.content.detail().is_none());
            assert_eq!(image.surface.high, surface.high);
            assert_eq!(image.surface.low, surface.low);
            assert_eq!(image.surface.width, surface.width);
            assert_eq!(image.surface.height, surface.height);
            retire_samples();
            retire_samples();
            DRAW_AUTHORIZATION.with(|authorization| {
                let authorization = authorization.borrow();
                assert!(authorization.draw.is_none());
            });
            drop(retired);
            drop(encoded);
            assert!(test_releases().is_empty());
            drop(submitted);
            assert_eq!(test_releases(), vec![next]);
            drop(probe);
            assert_eq!(test_releases(), vec![next, frame]);
        }
    }

    #[test]
    fn publication_custody_is_consumed_once_and_release_waits_for_readers() {
        reset_test_releases();
        let frame = frame_ready(1, 1, 1, 640, 480);
        assert!(SampleRead::acquire(frame).is_none());
        assert!(accept_publication(frame));
        let read = SampleRead::acquire(frame).unwrap();
        assert!(SampleRead::acquire(frame).is_none());
        assert!(!accept_publication(frame));
        // Replacement, navigation and shutdown may all ask to retire a sample
        // while an encoded/submitted read still owns the external GPU use.
        retire_publication(frame);
        retire_publication(frame);
        assert!(test_releases().is_empty());
        drop(read);
        assert_eq!(test_releases(), vec![frame]);
        assert!(!accept_publication(frame));
        assert!(SampleRead::acquire(frame).is_none());
        release(frame);
        assert_eq!(test_releases(), vec![frame]);
    }

    #[test]
    fn cancellation_and_slot_reuse_never_reacquire_a_receipt() {
        reset_test_releases();
        let old = frame_ready(1, 1, 1, 640, 480);
        assert!(accept_publication(old));
        release(old); // Rejected before any GPU work.
        assert!(SampleRead::acquire(old).is_none());
        let current = FrameReady {
            presentation_revision: 2,
            content_sequence: 2,
            ..old
        };
        assert!(accept_publication(current));
        record_drawn_detail(
            crate::view_model::test_support::physical_surface(old),
            [0, 0, 640, 480],
        );
        invalidate_drawn_slot(current);
        assert!(drawn_detail().is_none());
        assert!(SampleRead::acquire(old).is_none());
        let read = SampleRead::acquire(current).unwrap();
        release(old);
        assert_eq!(test_releases(), vec![old]);
        // Dropping the completion owner (including device teardown) settles
        // custody, even when the surface/pipeline no longer exists.
        drop(read);
        assert_eq!(test_releases(), vec![old, current]);
        assert!(!accept_publication(old));
        assert!(!accept_publication(current));
    }

    #[test]
    fn allocation_replacement_keeps_each_sample_read_independent() {
        reset_test_releases();
        let old = frame_ready(1, 1, 1, 640, 480);
        assert!(accept_publication(old));
        let old_read = SampleRead::acquire(old).unwrap();
        let replacement = FrameReady {
            high: 3,
            low: 4,
            ..old
        };
        assert!(accept_publication(replacement));
        let new_read = SampleRead::acquire(replacement).unwrap();
        retire_publication(old);
        retire_publication(replacement);
        assert!(test_releases().is_empty());
        assert!(SampleRead::acquire(old).is_none());
        assert!(SampleRead::acquire(replacement).is_none());
        drop(old_read);
        assert_eq!(test_releases(), vec![old]);
        assert!(!accept_publication(replacement));
        drop(new_read);
        assert_eq!(test_releases(), vec![old, replacement]);
    }

    #[test]
    fn display_draw_batches_and_probe_keep_independent_exact_sample_reads() {
        reset_test_releases();
        let frame = frame_ready(1, 1, 1, 640, 480);
        assert!(accept_publication(frame));
        let display = SampleRead::acquire(frame).unwrap();
        let probe = display.clone();
        let mut first_encoder = shader::Resources::default();
        let mut second_encoder = shader::Resources::default();
        let settlements = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let observed = settlements.clone();
        first_encoder.observe_settlement(move |outcome| observed.lock().unwrap().push(outcome));
        // Multiple widgets share one publication and one batch callback.
        for _ in 0..32 {
            first_encoder.retain(display.clone());
        }
        second_encoder.retain(display.clone());
        complete_sample(frame);
        drop(display);
        retire_publication(frame);
        release(frame);
        assert!(test_releases().is_empty());
        // An abandoned encoder drops only its own encoded reads. The same RAII
        // batch settles when wgpu invokes its containing submission callback.
        drop(first_encoder);
        assert_eq!(
            *settlements.lock().unwrap(),
            [shader::Settlement::Abandoned]
        );
        assert!(test_releases().is_empty());
        drop(probe);
        assert!(test_releases().is_empty());
        drop(second_encoder);
        assert_eq!(test_releases(), vec![frame]);
        complete_sample(frame);
        assert!(!copy_completed(frame));
    }

    #[test]
    fn both_slots_wait_for_their_own_readers_across_arena_retirement() {
        reset_test_releases();
        let mailbox = std::rc::Rc::new(std::cell::RefCell::new(FrameMailbox::default()));
        let wake = std::rc::Rc::new(iced::futures::task::AtomicWaker::new());
        COMPLETION_WAKE.with(|owner| {
            *owner.borrow_mut() = Some((std::rc::Rc::downgrade(&mailbox), wake));
        });
        let first = frame_ready(1, 1, 1, 640, 480);
        let second = FrameReady {
            slot: 1,
            content_sequence: 2,
            presentation_revision: 2,
            ..first
        };
        assert!(accept_publication(first));
        let fallback = SampleRead::acquire(first).unwrap();
        assert!(accept_publication(second));
        let incoming = SampleRead::acquire(second).unwrap();
        let mut encoded = shader::Resources::default();
        encoded.retain(fallback.clone());
        encoded.retain(incoming.clone());
        let newer = FrameReady {
            content_sequence: 3,
            presentation_revision: 3,
            ..first
        };
        assert!(!accept_publication(newer));
        drop(fallback);
        drop(incoming);
        // A predecessor's actual encoder remains live after its display owner.
        let replacement = FrameReady {
            high: 7,
            presentation_revision: 4,
            ..first
        };
        assert!(accept_publication(replacement));
        let display = SampleRead::acquire(replacement).unwrap();
        complete_sample(replacement);
        complete_sample(second);
        complete_sample(first);
        assert!(copy_completed(replacement) && copy_completed(second) && copy_completed(first));
        release(first);
        assert!(test_releases().is_empty());
        drop(encoded);
        assert_eq!(test_releases(), vec![first, second]);
        assert!(matches!(
            mailbox.borrow_mut().next_notification(),
            Some(Notification::Drawn)
        ));
        assert!(mailbox.borrow_mut().next_notification().is_none());
        assert!(copy_completed(replacement));
        assert!(accept_publication(newer));
        let current = SampleRead::acquire(newer).unwrap();
        release(first);
        complete_sample(first);
        assert!(!copy_completed(first));
        drop(current);
        drop(display);
        assert_eq!(test_releases(), vec![first, second, newer, replacement]);
        assert!(mailbox.borrow_mut().next_notification().is_none());
        COMPLETION_WAKE.with(|owner| *owner.borrow_mut() = None);
    }

    #[test]
    fn replaced_undrawn_pending_and_prepublication_copy_receipts_are_exact() {
        reset_test_releases();
        let first = frame_ready(1, 1, 1, 640, 480);
        let other_arena = FrameReady {
            high: 7,
            presentation_revision: 2,
            ..first
        };
        complete_sample(other_arena);
        complete_sample(first);
        assert!(copy_completed(first) && copy_completed(other_arena));
        assert!(accept_publication(first));
        let pending = SampleRead::acquire(first).unwrap();
        drop(pending); // Prepared/metadata-only work encoded no read.
        assert_eq!(test_releases(), vec![first]);
        assert!(copy_completed(other_arena));
        assert!(accept_publication(other_arena));
        retire_publication(other_arena); // No widget is needed to return capacity.
        assert_eq!(test_releases(), vec![first, other_arena]);
    }

    #[test]
    fn arena_retirement_waits_for_both_slots_draw_batches_and_probe() {
        reset_test_releases();
        let first = frame_ready(1, 1, 1, 640, 480);
        let second = FrameReady {
            slot: 1,
            presentation_revision: 2,
            ..first
        };
        let arena = crate::view_model::test_support::physical_surface(first);
        assert!(!arena_has_readers(arena)); // An undrawn import can retire now.
        assert!(accept_publication(first));
        let fallback = SampleRead::acquire(first).unwrap();
        assert!(accept_publication(second));
        let pending = SampleRead::acquire(second).unwrap();
        let probe = pending.clone();
        let mut submitted = shader::Resources::default();
        let mut abandoned = shader::Resources::default();
        for _ in 0..16 {
            submitted.retain(fallback.clone());
        }
        submitted.retain(pending.clone());
        abandoned.retain(pending.clone());
        assert!(arena_has_readers(arena));
        drop(fallback);
        drop(pending); // Removal of Imported's display state alone is insufficient.
        drop(abandoned); // No queue callback or successful frame is needed.
        assert!(arena_has_readers(arena));
        drop(submitted);
        assert!(arena_has_readers(arena)); // Probe custody is independent.
        assert_eq!(test_releases(), vec![first]);
        drop(probe);
        assert!(!arena_has_readers(arena)); // Exact last-reader destroy frontier.
        assert_eq!(test_releases(), vec![first, second]);
        release(first);
        release(second);
        complete_sample(first);
        assert!(!arena_has_readers(arena));
        assert_eq!(test_releases(), vec![first, second]);
    }

    #[test]
    fn retiring_predecessors_and_new_arena_have_independent_destroy_frontiers() {
        reset_test_releases();
        let first = frame_ready(1, 1, 1, 640, 480);
        let frames = std::array::from_fn::<_, ARENA_CAPACITY, _>(|index| FrameReady {
            high: first.high + index as u64,
            presentation_revision: first.presentation_revision + index as u64,
            ..first
        });
        let arenas = frames.map(crate::view_model::test_support::physical_surface);
        let mut readers = frames.map(|frame| {
            assert!(accept_publication(frame));
            Some(SampleRead::acquire(frame).unwrap())
        });
        let readiness = || arenas.map(|arena| !arena_has_readers(arena));
        assert_eq!(readiness(), [false, false, false]);
        drop(readers[1].take());
        assert_eq!(readiness(), [false, true, false]);
        release(frames[1]);
        complete_sample(frames[1]);
        assert_eq!(readiness(), [false, true, false]);
        drop(readers[0].take());
        assert_eq!(readiness(), [true, true, false]);
        // Stale predecessor settlement cannot destroy the newest arena,
        // despite identical physical slot numbers and content dimensions.
        release(frames[0]);
        complete_sample(frames[0]);
        assert_eq!(readiness(), [true, true, false]);
        drop(readers[2].take());
        assert_eq!(readiness(), [true, true, true]);
        assert_eq!(test_releases(), vec![frames[1], frames[0], frames[2]]);
    }

    #[test]
    fn undisplayed_publication_does_not_require_a_draw_to_retire_its_arena() {
        reset_test_releases();
        let frame = frame_ready(1, 1, 1, 640, 480);
        let arena = crate::view_model::test_support::physical_surface(frame);
        assert!(accept_publication(frame));
        assert!(!arena_has_readers(arena));
        retire_publication(frame);
        assert!(!arena_has_readers(arena));
        assert_eq!(test_releases(), vec![frame]);
    }

    #[test]
    fn native_frame_payload_is_direct_and_bounded() {
        let ready = FrameReady::parse(
            "00000000000000010000000000000002:0:1:3:4:5:640:480:00000000000000060000000000000007:1",
        )
        .expect("frame");
        assert_eq!(ready.slot, 1);
        assert_eq!(ready.presentation_revision, 5);
        assert!(ready.direct_sampling);
        assert_eq!((ready.source_high, ready.source_low), (6, 7));
        assert!(FrameReady::parse("00000000000000010000000000000002:0:2:3:4:5:640:480:00000000000000060000000000000007:1",).is_none());
    }

    #[test]
    fn native_mailbox_binding_is_bounded_to_two_retained_slots() {
        let mut frame = frame_ready(1, 2, 3, 640, 360);
        for layer in 0..1 {
            for slot in 0..MAILBOX_SLOTS {
                frame.layer = layer;
                frame.slot = slot;
                assert_eq!(
                    mailbox_binding(frame),
                    Some((layer * MAILBOX_SLOTS + slot) as usize)
                );
            }
        }
        frame.layer = 3;
        assert_eq!(mailbox_binding(frame), None);
    }
    #[test]
    fn prediction_metadata_keeps_identity_with_retained_pixels_and_video_revisions() {
        reset_test_releases();
        let model = crate::view_model::test_support::bootstrapped();
        let mut snapshot = crate::generated::fixture_predictimagemetadata().unwrap();
        snapshot.contentidentity = (1_u64 << 40) + 9;
        let session = crate::generated::presentation_source_session(
            crate::generated::PresentationSourceKind::Predict,
        );
        let install = |snapshot: &crate::generated::PredictImageMetadata, sequence| {
            let mut frame = frame_ready(session, sequence, sequence, 640, 480);
            // The completed first image retains its physical read until promotion.
            frame.slot = u32::from(sequence != 1);
            let mut product = snapshot.clone();
            product.frame = crate::view_model::test_support::visual_frame(
                crate::generated::PresentationSourceKind::Predict,
                sequence,
            );
            product.frame.extent.width = 640;
            product.frame.extent.height = 480;
            product.frame.content.width = 640;
            product.frame.content.height = 480;
            metadata::install(
                frame,
                640,
                480,
                sequence,
                &metadata::encode(
                    product.frame.clone(),
                    metadata::encode_product(crate::generated::ApplicationSystem::Predict, product),
                    None,
                ),
            )
            .unwrap();
            frame
        };
        let first = install(&snapshot, 1);
        assert!(accept_publication(first));
        let initial = metadata::pending(first).unwrap();
        let mut image = ImagePublication {
            surface: initial.surface,
            completed: Some(first),
            pending_sample: None,
            retained_read: SampleRead::acquire(first),
            content: initial.content,
            placement: Placement::Contain,
        };
        let mut viewport = ViewportOwner::default();
        viewport.synchronize_source(image.retained().unwrap());
        viewport.zoom = 2.0;
        viewport.pan_x = 17.0;
        let retained_identity = image.retained().unwrap().viewer_identity;
        for sequence in [2, 3] {
            // same-image overlay or sequential video frame
            let frame = install(&snapshot, sequence);
            let paired = metadata::surface(frame).unwrap();
            assert_eq!(paired.viewer_identity, retained_identity);
            assert_eq!(viewport.transform_for(paired).zoom, 2.0);
            metadata::retire(frame);
        }
        snapshot.contentidentity += 1; // different compiled/ordinary image
        let next = install(&snapshot, 4);
        assert!(accept_publication(next));
        let mut pending = metadata::pending(next).unwrap();
        pending.read = SampleRead::acquire(next);
        pending.complete = false;
        let next_surface = pending.surface;
        image.pending_sample = Some(pending);
        assert!(!image.promote(next, &model));
        assert_eq!(image.retained().unwrap().viewer_identity, retained_identity);
        assert_eq!(viewport.transform_for(image.retained().unwrap()).zoom, 2.0);
        assert_ne!(next_surface.viewer_identity, retained_identity);
        assert_eq!(viewport.transform_for(next_surface).zoom, 1.0);
        image.complete(next);
        assert!(image.promote(next, &model));
        assert_eq!(
            image.retained().unwrap().viewer_identity,
            next_surface.viewer_identity
        );
        viewport.synchronize_source(image.retained().unwrap());
        assert_eq!(viewport.zoom, 1.0);
        assert_eq!(viewport.pan_x, 0.0);
        drop(image);
    }
}
