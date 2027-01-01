//! Decode each canonical import once, before publishing its dimensions and
//! pixels. The browser needs neither file access nor a decoder on the draw path.
use crate::diagnostic::Result;
use image::codecs::{jpeg::JpegDecoder, png::PngDecoder, webp::WebPDecoder};
use image::{DynamicImage, ImageDecoder, ImageError, Limits};
use std::io::Cursor;

/// Oriented raster dimensions and location in the shared premultiplied pixel buffer.
pub struct Image {
    /// Horizontal pixel count after applying image orientation.
    pub width: u32,
    /// Vertical pixel count after applying image orientation.
    pub height: u32,
    /// Byte position of the first RGBA texel in the project's packed pixels.
    pub offset: usize,
}

/// Append oriented, premultiplied RGBA bytes from a static PNG, JPEG or WebP. The budget must cover
/// the existing buffer and the new pixels.
pub fn decode(
    extension: Option<&str>,
    bytes: &[u8],
    pixels: &mut Vec<u8>,
    budget: usize,
) -> Result<Image> {
    /// Per-axis decoder limit in pixels before orientation.
    const MAX_SIDE: u32 = 8192;
    /// Diagnostic shared by animated PNG and WebP imports.
    const ANIMATION: &str = "animated assets are unsupported, export a single frame";
    let mut limits = Limits::default();
    limits.max_image_width = Some(MAX_SIDE);
    limits.max_image_height = Some(MAX_SIDE);
    limits.max_alloc = Some(budget as u64);
    let invalid = |error: ImageError| match error {
        ImageError::Limits(_) => {
            format!("local image exceeds decoder limits ({MAX_SIDE} px per side, {budget} bytes)")
        }
        _ => format!("invalid local image: {error}"),
    };
    let input = Cursor::new(bytes);
    let mut decoder: Box<dyn ImageDecoder + '_> = match extension {
        Some("png") => {
            let png = PngDecoder::with_limits(input, limits.clone()).map_err(invalid)?;
            if png.is_apng().map_err(invalid)? {
                return Err(ANIMATION.into());
            }
            Box::new(png)
        }
        Some("jpg" | "jpeg") => Box::new(JpegDecoder::new(input).map_err(invalid)?),
        Some("webp") => {
            let webp = WebPDecoder::new(input).map_err(invalid)?;
            if webp.has_animation() {
                return Err(ANIMATION.into());
            }
            Box::new(webp)
        }
        Some("svg") => return Err("SVG is unsupported, export the graphic as a PNG".into()),
        _ => return Err("unsupported asset format, use OTF, TTF, PNG, JPEG or WebP".into()),
    };
    decoder.set_limits(limits).map_err(invalid)?;
    let (width, height) = decoder.dimensions();
    let offset = pixels.len();
    if width == 0 || height == 0 {
        return Err("local image must have nonzero dimensions".into());
    }
    if decoder.total_bytes() > budget as u64
        || 4 * width as usize * height as usize > budget - offset
    {
        return Err(format!(
            "decoded image data exceeds the {budget} byte limit"
        ));
    }
    let orientation = decoder.orientation().map_err(invalid)?;
    let mut image = DynamicImage::from_decoder(decoder).map_err(invalid)?;
    image.apply_orientation(orientation);
    let mut rgba = image.into_rgba8();
    let (width, height) = rgba.dimensions();
    // Filter premultiplied texels so invisible RGB cannot bleed across edges.
    for pixel in rgba.pixels_mut() {
        let alpha = u16::from(pixel[3]);
        if alpha != 255 {
            for channel in &mut pixel.0[..3] {
                *channel = ((u16::from(*channel) * alpha + 127) / 255) as u8;
            }
        }
    }
    if pixels.is_empty() {
        *pixels = rgba.into_raw();
    } else {
        pixels.extend_from_slice(rgba.as_raw());
    }
    Ok(Image {
        width,
        height,
        offset,
    })
}
