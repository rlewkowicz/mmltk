//! The text editor and input share the same blinking insertion point.
use crate::core::time::{Duration, Instant};
use std::cell::Cell;

const INTERVAL: u128 = 500;

thread_local! {
    static ELAPSED: Cell<Option<Duration>> = const { Cell::new(None) };
}

/// Sample the caret at a specified elapsed time for frame capture on this
/// thread. Pass `None` to resume normal focus-relative timing.
pub fn set_capture_time(time: Option<Duration>) {
    ELAPSED.set(time);
}

pub(crate) fn visible(now: Instant, updated: Instant) -> bool {
    let elapsed = ELAPSED.get().unwrap_or_else(|| now.saturating_duration_since(updated));
    (elapsed.as_millis() / INTERVAL).is_multiple_of(2)
}

pub(crate) fn next_redraw(now: Instant, updated: Instant) -> Option<Instant> {
    if ELAPSED.get().is_some() {
        return None;
    }
    let remaining = INTERVAL - now.saturating_duration_since(updated).as_millis() % INTERVAL;
    Some(now + Duration::from_millis(remaining as u64))
}
