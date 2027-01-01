/// The generation survives disarming so a queued expiry cannot release a later edit.
#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct TrailingDebounce {
    /// Nonzero timer identity after arming, retained across cancellation.
    generation: u64,
    /// Current wait in milliseconds, absent when the timer is disarmed.
    delay_ms: Option<u32>,
}

impl TrailingDebounce {
    /// Start a trailing delay in milliseconds and return its new nonzero generation.
    pub(crate) fn arm(&mut self, delay_ms: u32) -> u64 {
        self.generation = self.generation.wrapping_add(1).max(1);
        self.delay_ms = Some(delay_ms);
        self.generation
    }

    /// Adjust milliseconds only for a matching timer that is still pending.
    pub(crate) fn set_delay(&mut self, generation: u64, delay_ms: u32) {
        if generation == self.generation && self.delay_ms.is_some() {
            self.delay_ms = Some(delay_ms);
        }
    }

    /// Clear the pending delay without reusing its generation.
    pub(crate) fn disarm(&mut self) {
        self.delay_ms = None;
    }

    /// Consume a matching pending expiration once and reject stale notifications.
    pub(crate) fn expire(&mut self, generation: u64) -> bool {
        generation == self.generation && self.delay_ms.take().is_some()
    }

    /// Return the active generation and its delay in milliseconds when armed.
    pub(crate) fn pending(&self) -> Option<(u64, u32)> {
        self.delay_ms.map(|delay_ms| (self.generation, delay_ms))
    }

    /// Each caller maps its recipe to its own message, distinguishing equal
    /// keys across editors while preserving a timer through unrelated updates.
    pub(crate) fn subscription(&self) -> iced::Subscription<u64> {
        let Some(key) = self.pending() else {
            return iced::Subscription::none();
        };
        iced::Subscription::run_with(key, |&(generation, delay_ms)| {
            iced::futures::stream::once(async move {
                #[cfg(target_arch = "wasm32")]
                gloo_timers::future::TimeoutFuture::new(delay_ms).await;
                #[cfg(not(target_arch = "wasm32"))]
                {
                    let _ = delay_ms;
                    std::future::pending::<()>().await;
                }
                generation
            })
        })
    }
}
