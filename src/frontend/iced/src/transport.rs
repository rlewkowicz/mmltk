use crate::protocol::{self, ServerRecord};
use crate::transport_connection::Connection;

#[cfg(target_arch = "wasm32")]
use iced::Subscription;
#[cfg(any(target_arch = "wasm32", test))]
use iced::futures::SinkExt;
#[cfg(any(target_arch = "wasm32", test))]
use iced::futures::{FutureExt, Sink, StreamExt};

/// Collects the workspace endpoint and optional diagnostics supplied by the hosting page.
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct TransportConfig {
    /// Identifies the browser socket endpoint required to start the worker.
    pub websocket_url: String,
    /// Enables the integration control protocol for this page.
    pub integration: bool,
    /// Requests a GUI inspector session.
    pub inspector: bool,
    /// Enables presentation and delivery tracing.
    pub surface_trace: bool,
    /// Requests pixel evidence only alongside surface tracing.
    pub pixel_trace: bool,
    /// Selects the controlled pixel fixture in integration mode.
    pub integration_pixel_fixture: bool,
    /// Requests the window closure scenario through the page flag.
    pub integration_window_close: bool,
    /// Supplies the input dataset location for integration work.
    pub integration_dataset_source: String,
    /// Selects the integration destination for compiled data.
    pub integration_compiled_directory: String,
    /// Carries the requested integration resolution as page text.
    pub integration_resolution: String,
    /// Names the viewer scenario used to coordinate input settlement.
    pub integration_viewer_scenario: String,
    /// Supplies the alternate square dataset source.
    pub integration_square_source: String,
    /// Points to the compiled square dataset for scenario changes.
    pub integration_square_compiled: String,
}

impl TransportConfig {
    /// Parse browser query parameters, requiring a literal one for flags and defaulting missing
    /// strings to empty.
    #[cfg(target_arch = "wasm32")]
    pub fn from_page() -> Self {
        let search = web_sys::window()
            .and_then(|window| window.location().search().ok())
            .unwrap_or_default();
        let params = web_sys::UrlSearchParams::new_with_str(&search).ok();
        let flag = |name| {
            params
                .as_ref()
                .and_then(|params| params.get(name))
                .is_some_and(|value| value == "1")
        };
        let integration = flag("mmltk_integration");
        let surface_trace = flag("mmltk_surface_trace");
        Self {
            websocket_url: params
                .as_ref()
                .and_then(|params| params.get("mmltk_ws_url"))
                .unwrap_or_default(),
            integration,
            inspector: flag("mmltk_inspect"),
            surface_trace,
            pixel_trace: surface_trace && flag("mmltk_pixel_trace"),
            integration_pixel_fixture: integration && flag("mmltk_integration_pixel_fixture"),
            integration_window_close: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_window_close"))
                .is_some_and(|value| value == "1"),
            integration_dataset_source: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_dataset_source"))
                .unwrap_or_default(),
            integration_compiled_directory: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_compiled_directory"))
                .unwrap_or_default(),
            integration_resolution: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_resolution"))
                .unwrap_or_default(),
            integration_viewer_scenario: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_viewer_scenario"))
                .unwrap_or_default(),
            integration_square_source: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_square_source"))
                .unwrap_or_default(),
            integration_square_compiled: params
                .as_ref()
                .and_then(|params| params.get("mmltk_integration_square_compiled"))
                .unwrap_or_default(),
        }
    }

    /// Construct an inactive configuration with empty paths on native targets.
    #[cfg(not(target_arch = "wasm32"))]
    pub fn from_page() -> Self {
        Self {
            websocket_url: String::new(),
            integration: false,
            inspector: false,
            surface_trace: false,
            pixel_trace: false,
            integration_pixel_fixture: false,
            integration_window_close: false,
            integration_dataset_source: String::new(),
            integration_compiled_directory: String::new(),
            integration_resolution: String::new(),
            integration_viewer_scenario: String::new(),
            integration_square_source: String::new(),
            integration_square_compiled: String::new(),
        }
    }
}

/// Delivers connection changes, typed server records and local protocol failures to the app.
#[derive(Debug, Clone)]
pub enum TransportEvent {
    /// Exposes a new output handle for the current socket attempt.
    Connected(
        /// Shares access to the retained output queues with the worker.
        Connection,
    ),
    /// Provides the initial state and input identity for a session.
    Bootstrap(
        /// Carries the decoded bootstrap payload from the server.
        protocol::Bootstrap,
    ),
    /// Reports the outcome of an earlier application intent.
    IntentReply(
        /// Preserves the server reply for correlation with the pending request.
        protocol::IntentReply,
    ),
    // Keep the largest native snapshot out of every queued message and
    // every control's optional press and escape actions.
    /// Forwards a system update with its delivery semantics.
    SystemEvent(
        /// Owns the boxed event including its state revision.
        Box<protocol::SystemEvent>,
    ),
    /// Delivers an integration control acknowledgement.
    IntegrationControl(
        /// Extracts the receipt from the incoming control record.
        crate::generated::IntegrationControlReceipt,
    ),
    /// Signals that the integration input pressure observation has settled.
    IntegrationInputSettled,
    /// Follows accepted pending events when the current socket terminates.
    Disconnected(
        /// Explains why this socket attempt ended.
        String,
    ),
    /// Reports a configuration or record failure to the application.
    ProtocolError(
        /// Carries the diagnostic explaining the protocol failure.
        String,
    ),
    /// Identifies input refused by the remote application.
    Rejected(
        /// Preserves the typed rejection for interaction recovery.
        crate::generated::InteractionRejected,
    ),
}

/// Key the Iced worker subscription by the full transport configuration.
#[cfg(target_arch = "wasm32")]
pub fn subscription(config: TransportConfig) -> Subscription<TransportEvent> {
    Subscription::run_with(config, worker)
}

#[cfg(all(test, not(target_arch = "wasm32")))]
pub fn subscription(_config: TransportConfig) -> iced::Subscription<TransportEvent> {
    iced::Subscription::none()
}

/// Bounds decoded events awaiting the single application handoff.
const DECODED_EVENT_CAPACITY: usize = 64;

/// Open and service successive socket attempts, reporting a missing URL before starting any
/// attempt.
#[cfg(target_arch = "wasm32")]
fn worker(
    config: &TransportConfig,
) -> impl iced::futures::Stream<Item = TransportEvent> + 'static + use<> {
    let config = config.clone();
    // futures MPSC reserves one slot for its sole sender; zero extra slots is one handoff.
    iced::stream::channel(0, async move |mut output| {
        if config.websocket_url.is_empty() {
            let _ = output
                .send(TransportEvent::ProtocolError(
                    "browser page is missing mmltk_ws_url".into(),
                ))
                .await;
            return;
        }
        loop {
            let (sender, mut outbound) = futures_channel::mpsc::channel(1);
            let connection = Connection::new(sender);
            let (pending, reason) = match Socket::open(&config.websocket_url, &connection) {
                Err(error) => (std::collections::VecDeque::new(), error),
                Ok((socket, mut incoming)) => {
                    if output
                        .send(TransportEvent::Connected(connection.clone()))
                        .await
                        .is_err()
                    {
                        return;
                    }
                    let mut pending_events =
                        std::collections::VecDeque::with_capacity(DECODED_EVENT_CAPACITY);
                    let mut quiet_settlement_pending =
                        config.integration && config.integration_viewer_scenario == "quiet";
                    let reason = loop {
                        let event = next_socket_event(
                            &mut incoming,
                            &mut outbound,
                            &mut output,
                            !pending_events.is_empty(),
                        )
                        .await;
                        match event {
                            SocketEvent::Closed(reason) => break reason,
                            _ if connection.is_closed() => {
                                break "browser connection closed".into();
                            }
                            SocketEvent::Bytes(bytes) => {
                                let record = match protocol::decode_server(&bytes) {
                                    Ok(record) => record,
                                    Err(error) => {
                                        break format!(
                                            "invalid server CBOR record: {error} (record_bytes={})",
                                            bytes.len()
                                        );
                                    }
                                };
                                if let ServerRecord::Bootstrap(bootstrap) = &record
                                    && let Err(error) =
                                        connection.bind_input_epoch(bootstrap.input_epoch)
                                {
                                    break error;
                                }
                                if quiet_settlement_pending
                                    && connection.integration_pressure_settled()
                                {
                                    quiet_settlement_pending = false;
                                    if let Err(error) = retain_event(
                                        &mut pending_events,
                                        TransportEvent::IntegrationInputSettled,
                                    ) {
                                        break error;
                                    }
                                }
                                // Ordinary events enter the coalescer before the sole handoff.
                                if let Err(error) =
                                    retain_event(&mut pending_events, application_event(record))
                                {
                                    break error;
                                }
                            }
                            SocketEvent::Deliver => {
                                if let Some(event) = pending_events.pop_front() {
                                    if output.try_send(event).is_err() {
                                        break "application consumer closed".into();
                                    }
                                }
                            }
                            SocketEvent::Writable => {}
                        }
                        if socket.socket.ready_state() == web_sys::WebSocket::OPEN
                            && let Err(error) = incoming.flush(
                                &connection,
                                || socket.socket.buffered_bytes() as u32,
                                |bytes| socket.send(bytes),
                                |threshold| socket.arm_writable(threshold),
                            )
                        {
                            break error;
                        }
                    };
                    if config.surface_trace {
                        let message: String = reason.chars().take(2048).collect();
                        if let Ok(message) =
                            js_sys::JSON::stringify(&wasm_bindgen::JsValue::from_str(&message))
                            && let Some(message) = message.as_string()
                        {
                            crate::presentation_surface::emit_surface_trace(&format!(
                                "{{\"event\":\"iced.transport.disconnected\",\"message\":{message}}}"
                            ));
                        }
                    }
                    connection.close();
                    drop(socket);
                    (pending_events, reason)
                }
            };
            if deliver_terminal(&mut output, pending, reason)
                .await
                .is_err()
            {
                return;
            }
            gloo_timers::future::TimeoutFuture::new(250).await;
        }
    })
}

/// Drain accepted events in order before disconnect, propagating consumer closure.
#[cfg(any(target_arch = "wasm32", test))]
async fn deliver_terminal(
    output: &mut futures_channel::mpsc::Sender<TransportEvent>,
    pending: std::collections::VecDeque<TransportEvent>,
    reason: String,
) -> Result<(), futures_channel::mpsc::SendError> {
    // Accepted events retain their delivery order before the terminal edge.
    for event in pending {
        output.send(event).await?;
    }
    output.send(TransportEvent::Disconnected(reason)).await
}

/// Route each decoded server record to its typed application event.
fn application_event(record: ServerRecord) -> TransportEvent {
    match record {
        ServerRecord::Bootstrap(record) => TransportEvent::Bootstrap(record),
        ServerRecord::IntentReply(record) => TransportEvent::IntentReply(record),
        ServerRecord::SystemEvent(record) => TransportEvent::SystemEvent(Box::new(record)),
        ServerRecord::IntegrationControl(record) => {
            TransportEvent::IntegrationControl(record.receipt)
        }
        ServerRecord::InteractionRejected(record) => TransportEvent::Rejected(record),
    }
}

#[cfg(test)]
fn parse_inbound(encoded: &[u8]) -> TransportEvent {
    match protocol::decode_server(encoded) {
        Ok(record) => application_event(record),
        Err(error) => TransportEvent::ProtocolError(format!("invalid server CBOR record: {error}")),
    }
}

/// Emit stage and queue occupancy only when browser surface tracing is enabled.
#[cfg(any(target_arch = "wasm32", test))]
fn trace_delivery(stage: &str, pending: &std::collections::VecDeque<TransportEvent>) {
    #[cfg(target_arch = "wasm32")]
    if crate::presentation_surface::surface_trace_enabled() {
        let occupancy = pending.len();
        crate::presentation_surface::emit_surface_trace(&format!(
            "{{\"event\":\"iced.transport.{stage}\",\"count\":1,\"occupancy\":{occupancy},\"capacity\":{DECODED_EVENT_CAPACITY}}}"
        ));
    }
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (stage, pending);
}

/// Keep the newest state per variant, drop excess transient events and reject essential overflow.
#[cfg(any(target_arch = "wasm32", test))]
fn retain_event(
    pending: &mut std::collections::VecDeque<TransportEvent>,
    event: TransportEvent,
) -> Result<(), String> {
    trace_delivery("produced", pending);
    if let TransportEvent::SystemEvent(next) = &event {
        if next.delivery == crate::generated::EventDelivery::LatestState {
            if let Some((index, revision)) =
                pending
                    .iter()
                    .enumerate()
                    .find_map(|(index, prior)| match prior {
                        TransportEvent::SystemEvent(prior)
                            if prior.delivery == crate::generated::EventDelivery::LatestState
                                && std::mem::discriminant(&prior.event)
                                    == std::mem::discriminant(&next.event) =>
                        {
                            Some((index, prior.state_revision))
                        }
                        _ => None,
                    })
            {
                if next.state_revision <= revision {
                    trace_delivery("stale", pending);
                    return Ok(());
                }
                pending.remove(index);
                trace_delivery("coalesced", pending);
            }
        } else if next.delivery == crate::generated::EventDelivery::Transient
            && pending.len() == DECODED_EVENT_CAPACITY
        {
            return Ok(());
        }
    }
    if pending.len() == DECODED_EVENT_CAPACITY {
        return Err("essential application event continuity capacity exceeded".into());
    }
    pending.push_back(event);
    trace_delivery("enqueued", pending);
    Ok(())
}

/// Identifies the socket or channel operation the worker can service next.
#[cfg(any(target_arch = "wasm32", test))]
#[derive(Debug)]
enum SocketEvent {
    /// Indicates a producer wakeup or renewed socket capacity.
    Writable,
    /// Allows a retained event to enter the application channel.
    Deliver,
    /// Supplies an incoming binary message for decoding.
    Bytes(
        /// Owns the complete message copied by the browser callback.
        Vec<u8>,
    ),
    /// Ends the current worker attempt on socket or channel failure.
    Closed(
        /// Records the first termination reason from the selected event source.
        String,
    ),
}

/// Await ingress or producer activity alongside application readiness when a delivery is pending.
#[cfg(any(target_arch = "wasm32", test))]
async fn next_socket_event(
    incoming: &mut SocketEvents,
    outbound: &mut futures_channel::mpsc::Receiver<()>,
    output: &mut futures_channel::mpsc::Sender<TransportEvent>,
    has_pending: bool,
) -> SocketEvent {
    let deliver = iced::futures::future::poll_fn(|context| {
        if has_pending {
            std::pin::Pin::new(&mut *output).poll_ready(context)
        } else {
            std::task::Poll::Pending
        }
    })
    .fuse();
    iced::futures::pin_mut!(deliver);
    iced::futures::select! {
        ready = deliver => if ready.is_ok() { SocketEvent::Deliver } else { SocketEvent::Closed("application consumer closed".into()) },
        event = incoming.next().fuse() => event.unwrap_or_else(|| SocketEvent::Closed("WebSocket callback stream closed".into())),
        wake = outbound.next().fuse() => if wake.is_some() { SocketEvent::Writable } else { SocketEvent::Closed("browser connection sender closed".into()) },
    }
}

/// Tracks the browser's low-buffer notification across output turns.
#[derive(Default, PartialEq)]
enum SocketWritable {
    /// Permits a fresh check of socket capacity.
    #[default]
    Idle,
    /// Waits for the registered threshold callback before draining further receipts.
    Armed,
    /// Records a coalesced capacity notification for the next worker turn.
    Ready,
}

/// Serializes callback data and wakeups for the socket event stream.
#[cfg(any(target_arch = "wasm32", test))]
#[derive(Default)]
struct SocketIngress {
    /// Queues admitted binary messages in arrival order.
    bytes: std::collections::VecDeque<Vec<u8>>,
    /// Accounts for the combined payload bytes still awaiting delivery.
    byte_count: usize,
    /// Retains the first close or admission failure until queued bytes drain.
    terminal: Option<String>,
    /// Prevents duplicate capacity registrations while a callback is pending.
    writable: SocketWritable,
    /// Stores the most recent waiting stream task for a single wakeup.
    waker: Option<std::task::Waker>,
}
/// Shares bounded browser callback state with its stream consumer.
#[cfg(any(target_arch = "wasm32", test))]
#[derive(Clone, Default)]
struct SocketEvents(
    /// Keeps ingress alive under a mutex across callback clones.
    std::sync::Arc<std::sync::Mutex<SocketIngress>>,
);
#[cfg(any(target_arch = "wasm32", test))]
impl SocketEvents {
    /// Take and wake the registered consumer once if present.
    fn notify(state: &mut SocketIngress) {
        if let Some(waker) = state.waker.take() {
            waker.wake();
        }
    }
    /// Keep the original terminal reason and notify the consumer.
    fn close(&self, reason: String) {
        let mut state = self.0.lock().expect("socket ingress");
        state.terminal.get_or_insert(reason);
        Self::notify(&mut state);
    }
    /// Record a capacity edge and wake the stream unless already closed.
    fn writable(&self) {
        let mut state = self.0.lock().expect("socket ingress");
        if state.terminal.is_none() {
            state.writable = SocketWritable::Ready;
            Self::notify(&mut state);
        }
    }
    /// Flush connection output and arm a new threshold callback if receipts still need capacity.
    fn flush(
        &self,
        connection: &Connection,
        buffered: impl FnOnce() -> u32,
        send: impl FnMut(&[u8]) -> Result<(), String>,
        arm: impl FnOnce(u32) -> Result<(), String>,
    ) -> Result<(), String> {
        let can_drain = {
            let mut state = self.0.lock().expect("socket ingress");
            // A byte or producer event may have won the select after capacity
            // returned. This flush also services that coalesced writable edge.
            if state.writable == SocketWritable::Ready {
                state.writable = SocketWritable::Idle;
            }
            state.writable == SocketWritable::Idle && state.terminal.is_none()
        };
        let pending = connection.flush(
            || {
                if can_drain {
                    presentation_capacity(buffered())
                } else {
                    0
                }
            },
            send,
        )?;
        if can_drain && pending {
            self.0.lock().expect("socket ingress").writable = SocketWritable::Armed;
            arm(PRESENTATION_BUFFER_LIMIT - crate::transport_connection::PRESENTATION_RECORD_BYTES)?;
        }
        Ok(())
    }
    /// Copy only admitted messages, closing ingress on empty data or record and byte budget
    /// violations.
    fn bytes(&self, length: usize, copy: impl FnOnce() -> Vec<u8>) -> bool {
        let mut state = self.0.lock().expect("socket ingress");
        if state.terminal.is_some() {
            return false;
        }
        if length == 0
            || length > crate::generated::MAX_RECORD_WIRE_BYTES.saturating_sub(state.byte_count)
            || state.bytes.len() == 64
        {
            state.terminal = Some("WebSocket ingress byte or record capacity exceeded".into());
            Self::notify(&mut state);
            return false;
        }
        state.bytes.push_back(copy());
        state.byte_count += length;
        Self::notify(&mut state);
        true
    }
}
#[cfg(any(target_arch = "wasm32", test))]
impl iced::futures::Stream for SocketEvents {
    /// Yields one worker event per successful poll.
    type Item = SocketEvent;
    /// Prioritize queued messages over closure and writable edges, saving the task when idle.
    fn poll_next(
        self: std::pin::Pin<&mut Self>,
        context: &mut std::task::Context<'_>,
    ) -> std::task::Poll<Option<Self::Item>> {
        let mut state = self.0.lock().expect("socket ingress");
        if let Some(bytes) = state.bytes.pop_front() {
            state.byte_count -= bytes.len();
            return std::task::Poll::Ready(Some(SocketEvent::Bytes(bytes)));
        }
        if let Some(reason) = &state.terminal {
            return std::task::Poll::Ready(Some(SocketEvent::Closed(reason.clone())));
        }
        if state.writable == SocketWritable::Ready {
            state.writable = SocketWritable::Idle;
            return std::task::Poll::Ready(Some(SocketEvent::Writable));
        }
        state.waker = Some(context.waker().clone());
        std::task::Poll::Pending
    }
}

#[cfg(any(target_arch = "wasm32", test))]
impl Connection {
    /// Report recognized compositor feedback and return true only for accepted, timestamped
    /// presented or estimated frames.
    pub(crate) fn canvas_presented(
        &mut self,
        peer: u64,
        session: u64,
        revision: u64,
        publication: u64,
        stamp: u64,
        texture: u64,
        first: u64,
        last: u64,
        scope_and_quality: u64,
    ) -> bool {
        use crate::generated::LivePresentationStatus::*;
        // Native CompositorTypes.h owns the platform callback values.
        let status = match scope_and_quality as u8 {
            0 => Presented,
            1 => Estimated,
            2 => Discarded,
            3 => Unmatched,
            4 => UnsupportedClock,
            5 => Lost,
            6 => Hidden,
            _ => return false,
        };
        let matched = matches!(status, Presented | Estimated) && stamp != 0;
        self.observe_presentation(crate::generated::LivePresentationFeedback {
            capturesession: session,
            productrevision: revision,
            publication,
            monotonicns: stamp,
            status,
            peerepoch: peer,
            texture,
            firstobservedns: first,
            lastobservedns: last,
            surface: (scope_and_quality >> 8) as u32,
        }) && matched
    }
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/presentation_surface/graphics.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = bindWorkspaceReceipts)]
    //// Bind presentation and departure callbacks in JavaScript and return the unsubscription
    //// function.
    fn bind_workspace_receipts(
        presentation: &js_sys::Function,
        departure: &js_sys::Function,
    ) -> js_sys::Function;
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(extends = web_sys::WebSocket, js_name = WebSocket)]
    //// Extends the browser WebSocket binding with workspace capacity notification.
    type WorkspaceSocket;

    // Firefox exposes bufferedAmount as a WebIDL unsigned long long. Read the
    // JS number before saturating to our small byte budget.
    #[wasm_bindgen::prelude::wasm_bindgen(method, structural, getter, js_name = bufferedAmount)]
    //// Read the browser's buffered byte count as a JavaScript number for the worker’s capacity
    //// check.
    fn buffered_bytes(this: &WorkspaceSocket) -> f64;

    #[wasm_bindgen::prelude::wasm_bindgen(method, structural, catch, js_name = notifyWorkspaceWritable)]
    //// Install or clear the browser threshold callback, returning any JavaScript exception.
    fn notify_workspace_writable(
        this: &WorkspaceSocket,
        threshold: u32,
        callback: Option<&js_sys::Function>,
    ) -> Result<(), wasm_bindgen::JsValue>;
}

/// Owns a workspace WebSocket and keeps its Rust callbacks alive until teardown.
#[cfg(target_arch = "wasm32")]
struct Socket {
    /// Sends binary records and registers browser event handlers.
    socket: WorkspaceSocket,
    /// Retains the low-buffer callback that resumes receipt output.
    writable: wasm_bindgen::closure::Closure<dyn FnMut()>,
    /// Unsubscribes both workspace receipt callbacks during destruction.
    stop_receipts: js_sys::Function,
    /// Keeps the compositor observation handler alive for the binding.
    _presentation: wasm_bindgen::closure::Closure<
        dyn FnMut(u64, u64, u64, u64, u64, u64, u64, js_sys::Array) -> bool,
    >,
    /// Retains the handler for canvas departure notifications.
    _departure: wasm_bindgen::closure::Closure<dyn FnMut(u64, u64, u64, u32)>,
    /// Owns the handler for the socket's transition to open.
    _open: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::Event)>,
    /// Keeps incoming binary message copying active.
    _message: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::MessageEvent)>,
    /// Retains the browser error handler for this socket.
    _error: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::Event)>,
    /// Owns the callback that reports browser closure to ingress.
    _close: wasm_bindgen::closure::Closure<dyn FnMut(web_sys::CloseEvent)>,
}

#[cfg(target_arch = "wasm32")]
impl Socket {
    /// Create the socket with its callback stream and receipt bindings, returning a diagnostic on
    /// open failure.
    fn open(url: &str, connection: &Connection) -> Result<(Self, SocketEvents), String> {
        use wasm_bindgen::{JsCast, closure::Closure};
        let socket = web_sys::WebSocket::new(url)
            .map_err(|error| format!("WebSocket open failed: {error:?}"))?;
        socket.set_binary_type(web_sys::BinaryType::Arraybuffer);
        let receiver = SocketEvents::default();
        let capacity = receiver.clone();
        let writable = Closure::wrap(Box::new(move || capacity.writable()) as Box<dyn FnMut()>);
        let opened = receiver.clone();
        let open = Closure::wrap(Box::new(move |_: web_sys::Event| {
            opened.writable();
        }) as Box<dyn FnMut(_)>);
        let messages = receiver.clone();
        let message_socket = socket.clone();
        let message = Closure::wrap(Box::new(move |event: web_sys::MessageEvent| {
            let accepted = if let Ok(buffer) = event.data().dyn_into::<js_sys::ArrayBuffer>() {
                messages.bytes(buffer.byte_length() as usize, || {
                    js_sys::Uint8Array::new(&buffer).to_vec()
                })
            } else {
                messages.close("browser host sent a non-binary WebSocket message".into());
                false
            };
            if !accepted {
                let _ =
                    message_socket.close_with_code_and_reason(1002, "invalid or excess ingress");
            }
        }) as Box<dyn FnMut(_)>);
        let errors = receiver.clone();
        let error = Closure::wrap(Box::new(move |_: web_sys::Event| {
            errors.close("WebSocket failed".into());
        }) as Box<dyn FnMut(_)>);
        let closed = receiver.clone();
        let close = Closure::wrap(Box::new(move |event: web_sys::CloseEvent| {
            closed.close(format!(
                "WebSocket closed: {} {}",
                event.code(),
                event.reason()
            ));
        }) as Box<dyn FnMut(_)>);
        socket.set_onopen(Some(open.as_ref().unchecked_ref()));
        socket.set_onmessage(Some(message.as_ref().unchecked_ref()));
        socket.set_onerror(Some(error.as_ref().unchecked_ref()));
        socket.set_onclose(Some(close.as_ref().unchecked_ref()));
        let mut physical = connection.clone();
        let presentation = Closure::wrap(Box::new(
            move |peer,
                  session,
                  revision,
                  publication,
                  stamp,
                  texture,
                  first,
                  scope: js_sys::Array| {
                let Some(surface) = scope.get(0).as_f64() else {
                    return false;
                };
                let Some(quality) = scope.get(1).as_f64() else {
                    return false;
                };
                let Some(high) = scope.get(2).as_f64() else {
                    return false;
                };
                let Some(low) = scope.get(3).as_f64() else {
                    return false;
                };
                let last = ((high as u64) << 32) | low as u64;
                let scope = ((surface as u64) << 8) | quality as u64;
                physical.canvas_presented(
                    peer,
                    session,
                    revision,
                    publication,
                    stamp,
                    texture,
                    first,
                    last,
                    scope,
                )
            },
        )
            as Box<dyn FnMut(u64, u64, u64, u64, u64, u64, u64, js_sys::Array) -> bool>);
        let mut retired = connection.clone();
        let departure = Closure::wrap(Box::new(move |peer, session, revision, surface| {
            retired.observe_presentation(crate::generated::LivePresentationFeedback {
                capturesession: session,
                productrevision: revision,
                publication: 0,
                monotonicns: 0,
                status: crate::generated::LivePresentationStatus::Hidden,
                peerepoch: peer,
                texture: 0,
                firstobservedns: 0,
                lastobservedns: 0,
                surface,
            });
        }) as Box<dyn FnMut(u64, u64, u64, u32)>);
        let stop_receipts = bind_workspace_receipts(
            presentation.as_ref().unchecked_ref(),
            departure.as_ref().unchecked_ref(),
        );
        Ok((
            Self {
                socket: socket.unchecked_into(),
                writable,
                stop_receipts,
                _presentation: presentation,
                _departure: departure,
                _open: open,
                _message: message,
                _error: error,
                _close: close,
            },
            receiver,
        ))
    }
    /// Request a wakeup when buffered output falls to the supplied byte threshold.
    fn arm_writable(&self, threshold: u32) -> Result<(), String> {
        use wasm_bindgen::JsCast;
        self.socket
            .notify_workspace_writable(threshold, Some(self.writable.as_ref().unchecked_ref()))
            .map_err(|error| format!("WebSocket writable notification failed: {error:?}"))
    }
    /// Send one binary slice and translate a browser exception to an error string.
    fn send(&self, bytes: &[u8]) -> Result<(), String> {
        self.socket
            .send_with_u8_array(bytes)
            .map_err(|error| format!("WebSocket send failed: {error:?}"))
    }
}
#[cfg(target_arch = "wasm32")]
impl Drop for Socket {
    /// Cancel notifications, release receipt bindings and detach all handlers before closing the
    /// socket.
    fn drop(&mut self) {
        let _ = self.socket.notify_workspace_writable(0, None);
        let _ = self.stop_receipts.call0(&wasm_bindgen::JsValue::UNDEFINED);
        self.socket.set_onopen(None);
        self.socket.set_onmessage(None);
        self.socket.set_onerror(None);
        self.socket.set_onclose(None);
        let _ = self.socket.close();
    }
}

/// Reserves an eight-KiB browser buffering budget for presentation admission.
#[cfg(any(target_arch = "wasm32", test))]
const PRESENTATION_BUFFER_LIMIT: u32 = 8192;

/// Bound each burst by remaining byte headroom using a conservative allowance even for maximal
/// scalar values.
#[cfg(any(target_arch = "wasm32", test))]
fn presentation_capacity(buffered: u32) -> usize {
    use crate::transport_connection::{MAX_PRESENTATION_BURST, PRESENTATION_RECORD_BYTES};
    ((PRESENTATION_BUFFER_LIMIT.saturating_sub(buffered) / PRESENTATION_RECORD_BYTES) as usize)
        .min(MAX_PRESENTATION_BURST)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::application_codec::Value;
    use crate::protocol::{encode_envelope, object};

    #[test]
    fn shutdown_delivers_accepted_events_before_the_sole_terminal_edge() {
        use std::task::Context;
        let (mut output, mut consumer) = futures_channel::mpsc::channel(0);
        let pending = [1, 2]
            .map(|correlation| {
                TransportEvent::IntentReply(protocol::IntentReply {
                    correlation,
                    result: Ok(Value::Null),
                })
            })
            .into();
        let waker = iced::futures::task::noop_waker();
        let mut context = Context::from_waker(&waker);
        {
            let mut delivery =
                std::pin::pin!(deliver_terminal(&mut output, pending, "lost".into()));
            for expected in 1..=2 {
                assert!(delivery.as_mut().poll(&mut context).is_pending());
                assert!(
                    matches!(consumer.try_recv(), Ok(TransportEvent::IntentReply(reply)) if reply.correlation == expected)
                );
            }
            assert!(delivery.as_mut().poll(&mut context).is_pending());
            assert!(
                matches!(consumer.try_recv(), Ok(TransportEvent::Disconnected(reason)) if reason == "lost")
            );
            assert!(matches!(
                delivery.as_mut().poll(&mut context),
                std::task::Poll::Ready(Ok(()))
            ));
            assert!(consumer.try_recv().is_err());
        }
        drop(consumer);
        let mut failed = std::pin::pin!(deliver_terminal(
            &mut output,
            Default::default(),
            "open failed".into()
        ));
        assert!(matches!(
            failed.as_mut().poll(&mut context),
            std::task::Poll::Ready(Err(_))
        ));
    }

    #[test]
    fn presentation_waits_for_socket_headroom_and_limits_each_burst() {
        assert_eq!(presentation_capacity(0), 4);
        assert_eq!(presentation_capacity(8192 - 512), 2);
        assert_eq!(presentation_capacity(8192 - 256), 1);
        assert_eq!(presentation_capacity(8192 - 255), 0);
        assert_eq!(presentation_capacity(u32::MAX), 0);
    }

    #[test]
    fn socket_worker_drains_quiet_receipt_batches_and_waits_for_one_low_water_edge() {
        use crate::transport_connection::{MAX_PRESENTATION_BURST, presentation_fixture};
        use futures_channel::mpsc;
        use std::cell::Cell;
        use std::future::Future;
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, Ordering};
        use std::task::{Context, Poll, Wake, Waker};

        #[derive(Default)]
        struct WorkerWake(AtomicBool);
        impl Wake for WorkerWake {
            fn wake(self: Arc<Self>) {
                self.0.store(true, Ordering::Relaxed);
            }
        }

        let (sender, mut outbound) = mpsc::channel(1);
        let mut producer = Connection::new(sender);
        producer.bind_input_epoch(3).unwrap();
        let worker = producer.clone();
        let events = SocketEvents::default();
        let mut incoming = events.clone();
        let (mut output, _consumer) = mpsc::channel(0);
        let worker_wake = Arc::new(WorkerWake::default());
        let waker = Waker::from(worker_wake.clone());
        let mut next = || {
            worker_wake.0.store(false, Ordering::Relaxed);
            let turn = next_socket_event(&mut incoming, &mut outbound, &mut output, false);
            match std::pin::pin!(turn).poll(&mut Context::from_waker(&waker)) {
                Poll::Ready(event) => Some(event),
                Poll::Pending => None,
            }
        };
        let buffered = Cell::new(0_u32);
        let armed = Cell::new(None);
        let flush = |sent: &mut Vec<Vec<u8>>| {
            events
                .flush(
                    &worker,
                    || buffered.get(),
                    |bytes| {
                        buffered.set(buffered.get() + bytes.len() as u32);
                        sent.push(bytes.to_vec());
                        Ok(())
                    },
                    |threshold| {
                        assert!(armed.replace(Some(threshold)).is_none());
                        Ok(())
                    },
                )
                .unwrap();
        };
        // Drive the browser boundary separately from polling the worker. Posting
        // a task on arm and acknowledging bytes both use this same one-shot.
        let deliver_writable = || {
            if armed
                .get()
                .is_some_and(|threshold| buffered.get() <= threshold)
            {
                armed.set(None);
                events.writable();
                true
            } else {
                false
            }
        };
        let enqueue = |producer: &mut Connection, indices: std::ops::RangeInclusive<u64>| {
            indices
                .map(|index| {
                    let receipt = presentation_fixture(index);
                    assert!(producer.observe_presentation(receipt.clone()));
                    crate::generated::encode_live_ObservePresentation(receipt)
                        .unwrap()
                        .encode()
                        .unwrap()
                })
                .collect::<Vec<_>>()
        };

        // One ImageBridge batch exceeds the wake channel. Nothing else is sent.
        assert!(next().is_none());
        let expected = enqueue(&mut producer, 1..=32);
        for chunk in expected.chunks(MAX_PRESENTATION_BURST) {
            assert!(worker_wake.0.load(Ordering::Relaxed));
            assert!(matches!(next(), Some(SocketEvent::Writable)));
            let mut sent = Vec::new();
            flush(&mut sent);
            assert_eq!(sent.as_slice(), chunk);
            assert!(next().is_none());
            deliver_writable();
        }
        assert!(armed.get().is_none());
        assert!(!worker_wake.0.load(Ordering::Relaxed));
        assert!(next().is_none());

        // Ordinary output consumes the last headroom before the worker sizes
        // this burst. While blocked, ordinary traffic still goes straight out.
        let expected = enqueue(&mut producer, 33..=43);
        let mut sent = Vec::new();
        let mut ordinary = Vec::new();
        buffered.set(
            PRESENTATION_BUFFER_LIMIT - crate::transport_connection::PRESENTATION_RECORD_BYTES,
        );
        for correlation in 1..=2 {
            let command = crate::generated::encode_annotation_Stop(correlation).record;
            ordinary.push(command.clone().encode().unwrap());
            producer.send_intent(command).unwrap();
            assert!(matches!(next(), Some(SocketEvent::Writable)));
            flush(&mut sent);
            assert_eq!(sent, ordinary);
            assert!(armed.get().is_some());
            assert!(!deliver_writable());
        }
        // Any second producer wake coalesced with the control work does not
        // rearm the notification or send a receipt.
        if matches!(next(), Some(SocketEvent::Writable)) {
            flush(&mut sent);
        }
        assert_eq!(sent, ordinary);
        assert!(next().is_none());

        buffered.set(0);
        for chunk in expected.chunks(MAX_PRESENTATION_BURST) {
            assert!(!worker_wake.0.load(Ordering::Relaxed));
            assert!(deliver_writable());
            assert!(worker_wake.0.load(Ordering::Relaxed));
            assert!(!deliver_writable());
            assert!(matches!(next(), Some(SocketEvent::Writable)));
            sent.clear();
            flush(&mut sent);
            assert_eq!(sent.as_slice(), chunk);
            assert!(next().is_none());
        }
        assert!(!deliver_writable());

        // Close wins over a posted availability wake and retires the old peer.
        let expected = enqueue(&mut producer, 44..=51);
        assert!(matches!(next(), Some(SocketEvent::Writable)));
        sent.clear();
        flush(&mut sent);
        assert_eq!(sent.as_slice(), &expected[..MAX_PRESENTATION_BURST]);
        assert!(deliver_writable());
        events.close("peer closed while draining".into());
        assert!(
            matches!(next(), Some(SocketEvent::Closed(reason)) if reason == "peer closed while draining")
        );
        worker.close();
        assert!(!producer.observe_presentation(presentation_fixture(52)));

        let (mut replacement, _capture) = Connection::test_channel_with_epoch(4);
        let mut receipt = presentation_fixture(53);
        assert!(!replacement.observe_presentation(receipt.clone()));
        receipt.peerepoch = 4;
        assert!(replacement.observe_presentation(receipt));
        assert_eq!(
            SocketEvents::default().flush(
                &replacement,
                || 0,
                |_| Err("failed receipt send".into()),
                |_| panic!("a failed socket must not rearm"),
            ),
            Err("failed receipt send".into()),
        );
    }

    #[test]
    fn dataset_coalescing_keeps_discrete_settlement_and_new_generation_order() {
        let mut state = crate::view_model::test_support::bootstrapped()
            .workflow
            .dataset
            .unwrap();
        let mut queue = std::collections::VecDeque::new();
        let event = |state: &crate::generated::ArtifactUiState| {
            TransportEvent::SystemEvent(Box::new(crate::protocol::SystemEvent {
                delivery: crate::generated::EventDelivery::LatestState,
                state_revision: state.revision,
                event: crate::generated::ApplicationEvent::DatasetDatasetProgress(
                    crate::view_model::test_support::dataset_progress(state),
                ),
            }))
        };
        state.revision = 1;
        state.generation = 1;
        state.active = true;
        retain_event(&mut queue, event(&state)).unwrap();
        let stale = event(&state);
        retain_event(
            &mut queue,
            TransportEvent::SystemEvent(Box::new(crate::protocol::SystemEvent {
                delivery: crate::generated::EventDelivery::Critical,
                state_revision: 0,
                event: crate::generated::ApplicationEvent::DatasetDatasetChanged(
                    crate::generated::DatasetChanged {
                        snapshot: state.clone(),
                    },
                ),
            })),
        )
        .unwrap();
        state.revision = 3;
        state.generation = 2;
        retain_event(&mut queue, event(&state)).unwrap();
        retain_event(&mut queue, stale).unwrap();
        assert_eq!(queue.len(), 2);
        assert!(
            matches!(queue.pop_front(), Some(TransportEvent::SystemEvent(value)) if value.delivery == crate::generated::EventDelivery::Critical)
        );
        assert!(
            matches!(queue.pop_front(), Some(TransportEvent::SystemEvent(value)) if value.state_revision == 3)
        );
    }

    #[test]
    fn reconnect_configuration_carries_only_the_socket_boundary() {
        let config = TransportConfig::from_page();
        assert!(config.websocket_url.is_empty());
        assert!(!config.integration);
        assert!(!config.integration_window_close);
    }

    #[test]
    fn inbound_protocol_failures_are_terminal_for_the_current_peer() {
        let invalid = encode_envelope(
            "Unknown",
            &object([(
                "protocol_version",
                Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
            )]),
        )
        .expect("fixture");
        assert!(matches!(
            parse_inbound(&invalid),
            TransportEvent::ProtocolError(_)
        ));
        use iced::futures::Stream;
        let mut ingress = SocketEvents::default();
        let waker = iced::futures::task::noop_waker();
        let mut context = std::task::Context::from_waker(&waker);
        assert!(
            std::pin::Pin::new(&mut ingress)
                .poll_next(&mut context)
                .is_pending()
        );
        assert!(ingress.bytes(1, || vec![0xa2]));
        ingress.writable();
        let std::task::Poll::Ready(Some(SocketEvent::Bytes(partial))) =
            std::pin::Pin::new(&mut ingress).poll_next(&mut context)
        else {
            panic!("queued bytes");
        };
        assert!(matches!(
            std::pin::Pin::new(&mut ingress).poll_next(&mut context),
            std::task::Poll::Ready(Some(SocketEvent::Writable))
        ));
        assert!(matches!(
            parse_inbound(&partial),
            TransportEvent::ProtocolError(_)
        ));
        assert!(ingress.bytes(crate::generated::MAX_RECORD_WIRE_BYTES, || {
            vec![0; crate::generated::MAX_RECORD_WIRE_BYTES]
        }));
        assert!(!ingress.bytes(1, || panic!("overflow must not copy browser memory")));
        ingress.close("later close cannot overwrite capacity failure".into());
        ingress.writable();
        assert!(
            matches!(std::pin::Pin::new(&mut ingress).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Bytes(bytes))) if bytes.len() == crate::generated::MAX_RECORD_WIRE_BYTES)
        );
        assert!(
            matches!(std::pin::Pin::new(&mut ingress).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Closed(reason))) if reason.contains("capacity"))
        );
        assert!(!ingress.bytes(1, || panic!("terminal peer cannot accept more bytes")));
        let mut records = SocketEvents::default();
        for value in 0..64 {
            assert!(records.bytes(1, || vec![value]));
        }
        assert!(!records.bytes(1, || panic!("record overflow must not allocate")));
        records.writable();
        for expected in 0..64 {
            assert!(
                matches!(std::pin::Pin::new(&mut records).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Bytes(bytes))) if bytes == vec![expected])
            );
        }
        assert!(
            matches!(std::pin::Pin::new(&mut records).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Closed(reason))) if reason.contains("capacity"))
        );
        let mut closed = SocketEvents::default();
        assert!(closed.bytes(1, || vec![1]));
        assert!(closed.bytes(1, || vec![2]));
        closed.close("WebSocket closed: 1001 going away".into());
        closed.close("later error".into());
        closed.writable();
        assert!(!closed.bytes(1, || panic!("terminal callback rejects before copy")));
        for expected in [1, 2] {
            assert!(
                matches!(std::pin::Pin::new(&mut closed).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Bytes(bytes))) if bytes == vec![expected])
            );
        }
        for _ in 0..2 {
            assert!(
                matches!(std::pin::Pin::new(&mut closed).poll_next(&mut context), std::task::Poll::Ready(Some(SocketEvent::Closed(reason))) if reason == "WebSocket closed: 1001 going away")
            );
        }

        let snapshot = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| {
                if let crate::generated::ApplicationSnapshot::Annotation(value) = fact.value {
                    Some(value)
                } else {
                    None
                }
            })
            .unwrap();
        let state = |revision, delivery| {
            let mut snapshot = snapshot.clone();
            snapshot.revision = revision;
            TransportEvent::SystemEvent(Box::new(crate::protocol::SystemEvent {
                delivery,
                state_revision: if delivery == crate::generated::EventDelivery::LatestState {
                    revision
                } else {
                    0
                },
                event: crate::generated::ApplicationEvent::AnnotationAnnotationChanged(
                    crate::generated::AnnotationChanged { snapshot },
                ),
            }))
        };
        let edge = |correlation| {
            TransportEvent::IntentReply(crate::protocol::IntentReply {
                correlation,
                result: Ok(Value::Null),
            })
        };
        let drain_latest = |pending: &mut std::collections::VecDeque<TransportEvent>,
                            correlations: std::ops::Range<u64>| {
            for expected in correlations {
                assert!(
                    matches!(pending.pop_front(), Some(TransportEvent::IntentReply(reply)) if reply.correlation == expected)
                );
            }
            let Some(TransportEvent::SystemEvent(record)) = pending.pop_front() else {
                panic!("expected the latest annotation state");
            };
            assert!(matches!(
                record.event,
                crate::generated::ApplicationEvent::AnnotationAnnotationChanged(changed)
                    if changed.snapshot.revision == 130
            ));
        };
        let mut pending = std::collections::VecDeque::with_capacity(64);
        retain_event(
            &mut pending,
            state(1, crate::generated::EventDelivery::LatestState),
        )
        .unwrap();
        retain_event(&mut pending, edge(1)).unwrap();
        retain_event(
            &mut pending,
            state(2, crate::generated::EventDelivery::LatestState),
        )
        .unwrap();
        retain_event(&mut pending, edge(2)).unwrap();
        for revision in 3..=130 {
            retain_event(
                &mut pending,
                state(revision, crate::generated::EventDelivery::LatestState),
            )
            .unwrap();
            assert_eq!(
                pending.len(),
                3,
                "blocked delivery retains only the latest state and discrete edges"
            );
        }
        drain_latest(&mut pending, 1..3);
        retain_event(
            &mut pending,
            state(11, crate::generated::EventDelivery::LatestState),
        )
        .unwrap();
        retain_event(&mut pending, edge(3)).unwrap();
        for revision in [10, 11, 0] {
            let mut older = state(revision, crate::generated::EventDelivery::LatestState);
            if let TransportEvent::SystemEvent(record) = &mut older
                && let crate::generated::ApplicationEvent::AnnotationAnnotationChanged(changed) =
                    &mut record.event
            {
                changed.snapshot.busy = true;
            }
            retain_event(&mut pending, older).unwrap();
            assert_eq!(pending.len(), 2);
            let Some(TransportEvent::SystemEvent(record)) = pending.front() else {
                panic!("expected the retained annotation state");
            };
            assert_eq!(record.state_revision, 11);
            assert!(matches!(
                &record.event,
                crate::generated::ApplicationEvent::AnnotationAnnotationChanged(changed)
                    if changed.snapshot.revision == 11 && !changed.snapshot.busy
            ));
            assert!(
                matches!(pending.back(), Some(TransportEvent::IntentReply(reply)) if reply.correlation == 3)
            );
        }
        retain_event(
            &mut pending,
            state(12, crate::generated::EventDelivery::LatestState),
        )
        .unwrap();
        assert!(
            matches!(pending.pop_front(), Some(TransportEvent::IntentReply(reply)) if reply.correlation == 3)
        );
        assert!(matches!(
            pending.pop_front(),
            Some(TransportEvent::SystemEvent(record)) if record.state_revision == 12
        ));
        for correlation in 0..63 {
            retain_event(&mut pending, edge(correlation)).unwrap();
        }
        for revision in 1..=130 {
            retain_event(
                &mut pending,
                state(revision, crate::generated::EventDelivery::LatestState),
            )
            .unwrap();
            assert_eq!(pending.len(), 64);
        }
        retain_event(
            &mut pending,
            state(131, crate::generated::EventDelivery::Transient),
        )
        .unwrap();
        assert_eq!(pending.len(), 64, "transient overflow is dropped");
        assert!(
            retain_event(
                &mut pending,
                state(132, crate::generated::EventDelivery::Critical)
            )
            .is_err()
        );
        drain_latest(&mut pending, 0..63);
    }
}
