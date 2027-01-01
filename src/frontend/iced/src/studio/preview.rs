use std::borrow::Cow;
use std::sync::OnceLock;

/// Holds the complete compiled token tables after applying any preview edits.
#[derive(Clone)]
pub(super) struct Values {
    /// Stores nonnegative scalar values by compiled token index.
    pub(super) numbers: [f32; NUMBERS],
    /// Pairs light and dark RGBA bytes for each color slot.
    pub(super) colors: [[[u8; 4]; 2]; COLORS],
    /// Borrows default strings and owns edited UTF-8 text.
    pub(super) text: [Cow<'static, str>; TEXT],
}
/// Bundles the resolved token tables with any replacement layout catalog.
type Installed = (Values, Option<super::layout::Catalog>);
/// Publishes a single immutable preview to all layout consumers.
static EDITED: OnceLock<Installed> = OnceLock::new();

/// Borrow the installed token tables or the compiled defaults before installation.
pub(super) fn values() -> &'static Values {
    EDITED.get().map_or(&DEFAULTS, |(values, _)| values)
}

/// Return the replacement catalog only when the installed preview supplied one.
pub(super) fn catalog() -> Option<&'static super::layout::Catalog> {
    EDITED.get().and_then(|(_, catalog)| catalog.as_ref())
}

/// Decode lowercase hex and install it once before layout starts, returning a diagnostic on
/// failure.
pub(crate) fn install(hex: &str) -> Result<(), &'static str> {
    let setup = decode(hex)?;
    if super::layout::started() {
        return Err("Studio layout already active");
    }
    EDITED
        .set(setup)
        .map_err(|_| "Studio values already installed")
}
/// Validate revision, framing and strictly increasing slot edits against defaults without
/// publishing partial state.
fn decode(hex: &str) -> Result<Installed, &'static str> {
    /// Reports invalid encoding, slot contents or framing separately from a version mismatch.
    const BAD: &str = "malformed Studio values";
    /// Convert one lowercase hexadecimal byte to a nibble or reject the preview.
    fn digit(value: u8) -> Result<u8, &'static str> {
        match value {
            b'0'..=b'9' => Ok(value - b'0'),
            b'a'..=b'f' => Ok(value - b'a' + 10),
            _ => Err(BAD),
        }
    }
    if !(36..=65536).contains(&hex.len()) || !hex.len().is_multiple_of(2) {
        return Err(BAD);
    }
    let mut bytes = Vec::with_capacity(hex.len() / 2);
    for pair in hex.as_bytes().chunks_exact(2) {
        bytes.push((digit(pair[0])? << 4) | digit(pair[1])?);
    }
    let mut input = bytes
        .strip_prefix(&REVISION.to_le_bytes())
        .ok_or("Studio version mismatch")?;
    let size = input.split_off(..2).ok_or(BAD)?;
    if u16::from_le_bytes([size[0], size[1]]) as usize != bytes.len() {
        return Err(BAD);
    }
    let mut updated = DEFAULTS.clone();
    let mut previous = None;
    let mut catalog = None;
    while !input.is_empty() {
        let [i, j, n, m] = *input.first_chunk().ok_or(BAD)?;
        input = &input[4..];
        let index = u16::from_le_bytes([i, j]) as usize;
        if previous.is_some_and(|p| p >= index) {
            return Err(BAD);
        }
        previous = Some(index);
        let data = input
            .split_off(..u16::from_le_bytes([n, m]) as usize)
            .ok_or(BAD)?;
        if index < NUMBERS {
            let value = f32::from_le_bytes(data.try_into().map_err(|_| BAD)?);
            if !(0.0..=1_000_000.).contains(&value) {
                return Err(BAD);
            }
            updated.numbers[index] = value;
        } else if index < NUMBERS + COLORS {
            let (light, dark) = data.split_at_checked(4).ok_or(BAD)?;
            updated.colors[index - NUMBERS] = [
                light.try_into().map_err(|_| BAD)?,
                dark.try_into().map_err(|_| BAD)?,
            ];
        } else if index == NUMBERS + COLORS + TEXT {
            catalog = Some(super::layout::edited(data).map_err(|_| BAD)?);
        } else {
            let slot = updated.text.get_mut(index - NUMBERS - COLORS).ok_or(BAD)?;
            let text = std::str::from_utf8(data).map_err(|_| BAD)?;
            if text.trim().is_empty() {
                return Err(BAD);
            }
            *slot = Cow::Owned(text.to_owned());
        }
    }
    Ok((updated, catalog))
}

#[cfg(test)]
#[test]
fn bootstrap_checks_identity_complete_records_and_types_before_installation() {
    use std::fmt::Write;
    fn packet(items: &[(usize, &[u8])]) -> String {
        let mut bytes = REVISION.to_le_bytes().to_vec();
        bytes.extend([0; 2]);
        for &(index, data) in items {
            bytes.extend((index as u16).to_le_bytes());
            bytes.extend((data.len() as u16).to_le_bytes());
            bytes.extend(data);
        }
        let size = bytes.len() as u16;
        bytes[16..18].copy_from_slice(&size.to_le_bytes());
        let mut result = String::new();
        for b in bytes {
            write!(result, "{b:02x}").unwrap();
        }
        result
    }
    assert!(decode(&packet(&[])).is_ok());
    let entry = super::reader::INDEX;
    let source = super::layout_data::FILES
        .iter()
        .find(|(path, _)| *path == entry)
        .unwrap()
        .1;
    let index = NUMBERS + COLORS + TEXT;
    let mut change = Vec::new();
    let reference = super::layout::choices();
    let edited = source.replacen(
        &format!("key=\"{}\"", reference[0].key),
        "key=\"local-choice\"",
        1,
    );
    change.extend((entry.len() as u16).to_le_bytes());
    change.extend(entry.as_bytes());
    change.push(1);
    change.extend((edited.len() as u16).to_le_bytes());
    change.extend(edited.as_bytes());
    let (_, catalog) = decode(&packet(&[(index, &change)])).unwrap();
    assert_eq!(catalog.unwrap().choices[0].key, "local-choice");
    assert_eq!(super::layout::choices()[0].key, reference[0].key);
    assert!(decode(&packet(&[(index, &change.repeat(2))])).is_err());
    change.pop();
    assert!(decode(&packet(&[(index, &change)])).is_err());
    assert!(install("not hex").is_err());
    assert!(decode(&"aa".repeat(32769)).is_err());
    let mut wrong_version = packet(&[]);
    let different = if wrong_version.starts_with('a') {
        "b"
    } else {
        "a"
    };
    wrong_version.replace_range(0..1, different);
    assert!(decode(&wrong_version).is_err());
    let one = 1f32.to_le_bytes();
    let text = NUMBERS + COLORS;
    let label = "Δ 😀";
    if NUMBERS > 0 && TEXT > 0 {
        let valid = packet(&[(0, &one), (text, label.as_bytes())]);
        let parsed = decode(&valid).unwrap();
        assert_eq!(parsed.0.numbers.first(), Some(&1.));
        assert_eq!(parsed.0.text.first().unwrap(), label);
        assert!(decode(&valid[..valid.len() - 2]).is_err());
        assert!(decode(&packet(&[(0, &one), (0, &one)])).is_err());
        assert!(decode(&packet(&[(0, &f32::NAN.to_le_bytes())])).is_err());
        assert!(decode(&packet(&[(text, &[0xff])])).is_err());
        assert!(decode(&packet(&[(text + TEXT, b"test")])).is_err());
    }
    assert!(std::ptr::eq(values(), &DEFAULTS));
}
