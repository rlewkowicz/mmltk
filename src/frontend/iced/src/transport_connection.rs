#[cfg(test)]
use crate::generated::ClientRecord;
use crate::protocol::client_records::{Intent, ScheduledInteraction};
use futures_channel::mpsc;
use std::collections::VecDeque;
use std::fmt;
use std::sync::{Arc, Mutex};

/// Sets the normal record admission threshold, with ordered document and mouse traffic allowed to
/// grow beyond it.
const OUTBOUND_CAPACITY: usize = 64;

/// Limits the number of presentation observations sent in a single flush.
pub(crate) const MAX_PRESENTATION_BURST: usize = 4;
/// Budgets wire bytes per scalar receipt when calculating socket headroom.
pub(crate) const PRESENTATION_RECORD_BYTES: u32 = 256;

/// Independent scalar receipts, including the observed extent of a dropped batch.
#[derive(Debug)]
struct PresentationReceipts(
    /// Queues individual observations and loss summaries independently of application input.
    VecDeque<crate::generated::LivePresentationFeedback>,
);
impl Default for PresentationReceipts {
    /// Allocate room for a complete receipt batch up front.
    fn default() -> Self {
        Self(VecDeque::with_capacity(Self::CAPACITY))
    }
}
impl PresentationReceipts {
    /// Bounds queued feedback before collapsing a lost batch.
    const CAPACITY: usize = 128;

    /// Replace a full batch with a loss summary for its greatest surface and texture pair before
    /// appending the new observation.
    fn push(&mut self, receipt: crate::generated::LivePresentationFeedback) {
        if self.0.len() == Self::CAPACITY {
            // Physical feedback can arrive out of order. Preserve loss for the most
            // recent canvas lifetime, including every missing receipt for its capture.
            let mut loss = self
                .0
                .iter()
                .max_by_key(|item| (item.surface, item.texture))
                .expect("full receipt queue")
                .clone();
            for pending in self.0.drain(..) {
                if pending.peerepoch == loss.peerepoch
                    && pending.capturesession == loss.capturesession
                {
                    if pending.firstobservedns != 0
                        && (loss.firstobservedns == 0
                            || pending.firstobservedns < loss.firstobservedns)
                    {
                        loss.firstobservedns = pending.firstobservedns;
                    }
                    loss.lastobservedns = loss.lastobservedns.max(pending.lastobservedns);
                }
            }
            loss.status = crate::generated::LivePresentationStatus::Lost;
            loss.monotonicns = 0;
            loss.publication = 0;
            self.0.push_back(loss);
        }
        self.0.push_back(receipt);
    }
    /// Take the oldest retained observation or loss summary if available.
    fn pop(&mut self) -> Option<crate::generated::LivePresentationFeedback> {
        self.0.pop_front()
    }
}

/// Holds synchronized output state shared by producers and the socket worker.
#[derive(Debug)]
struct Outbound {
    /// Preserves application input order through peer binding and encoding.
    records: VecDeque<OutboundRecord>,
    /// Keeps feedback separate from ordered input under socket pressure.
    presentations: PresentationReceipts,
    /// Prevents further admission after teardown begins.
    closed: bool,
    /// Binds outgoing mouse data and feedback to a nonzero bootstrapped peer.
    epoch: u64,
    /// Remembers a producer waiting for normal queue capacity.
    writable: Option<std::task::Waker>,
    /// Tracks the integration sequence, admitted mouse count and whether pressure was entered.
    pressure_observation: Option<(u64, usize, bool)>,
    /// Reuses temporary storage for generated record encoding.
    scratch: Vec<u8>,
    /// Retains wire buffer capacity between records for immediate socket sends.
    encoded: Vec<u8>,
    /// Latches successful interaction submissions by generated opcode.
    submitted_interactions: [bool; crate::generated::INTERACTION_COUNT],
}
impl Default for Outbound {
    /// Reserve ordinary queue capacity with no bound peer or pending submissions.
    fn default() -> Self {
        Self {
            records: VecDeque::with_capacity(OUTBOUND_CAPACITY),
            presentations: PresentationReceipts::default(),
            closed: false,
            epoch: 0,
            writable: None,
            pressure_observation: None,
            scratch: Vec::new(),
            encoded: Vec::new(),
            submitted_interactions: [false; crate::generated::INTERACTION_COUNT],
        }
    }
}
impl Outbound {
    /// Borrow the submission flag for a known interaction endpoint.
    fn submission(&mut self, endpoint: u64) -> Option<&mut bool> {
        let opcode = crate::generated::interaction_opcode(endpoint)?;
        Some(&mut self.submitted_interactions[opcode])
    }
}

/// Retains a typed client command until the worker can encode it.
#[derive(Debug)]
enum OutboundRecord {
    /// Carries an application request subject to document ordering rules.
    Intent(
        /// Owns the intent until socket submission.
        Intent,
    ),
    /// Defers encoding and permits eligible adjacent replacement.
    Interaction(
        /// Carries the endpoint payload and scheduling policy.
        ScheduledInteraction,
    ),
    /// Preserves ordered workspace pointer input until peer binding.
    Mouse(
        /// Holds the mouse sample whose epoch is supplied during flush.
        crate::generated::WorkspaceMouse,
    ),
    /// Queues integration commands through ordinary admission.
    IntegrationControl(
        /// Owns a typed control request awaiting encoding.
        crate::generated::IntegrationControl,
    ),
}

/// Distinguishes queue admission from an intentionally discarded interaction.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SendDisposition {
    /// Reports accepted input including replacement of an adjacent sample.
    Queued,
    /// Indicates that a saturated queue could not retain this interaction.
    Dropped,
}

/// Explains why a producer could not retain or signal its record.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OutboundSendError {
    /// Indicates teardown or loss of the worker receiver.
    Closed,
    /// Reports saturation of the ordinary admission budget.
    Capacity,
    /// Indicates that the queue could not reserve space for another record.
    Allocation,
}

impl fmt::Display for OutboundSendError {
    /// Render a short reason for the failed output operation.
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(match self {
            Self::Closed => "browser connection is closed",
            Self::Capacity => "outbound capacity is exhausted",
            Self::Allocation => "retained input allocation failed",
        })
    }
}

impl std::error::Error for OutboundSendError {}

/// Shares synchronized output and a wakeup sender across application producers.
#[derive(Debug, Clone)]
pub struct Connection {
    /// Signals pending work without moving records through the wakeup channel.
    outbound: mpsc::Sender<()>,
    /// Keeps queue contents, peer identity and submission state shared across clones.
    retained: Arc<Mutex<Outbound>>,
}

impl Connection {
    /// Read and clear the endpoint's submission flag, returning false for an unknown endpoint.
    pub(crate) fn take_interaction_submission(&self, endpoint: u64) -> bool {
        self.retained
            .lock()
            .expect("connection output")
            .submission(endpoint)
            .is_some_and(std::mem::take)
    }
    /// Begin a fresh pressure observation for the supplied integration sequence.
    pub(crate) fn observe_integration_pressure(&self, sequence: u64) {
        self.retained
            .lock()
            .expect("connection output")
            .pressure_observation = Some((sequence, 0, false));
    }
    /// Require observed pressure and an empty input queue before declaring settlement.
    pub(crate) fn integration_pressure_settled(&self) -> bool {
        let retained = self.retained.lock().expect("connection output");
        retained
            .pressure_observation
            .is_some_and(|(_, _, entered)| entered)
            && retained.records.is_empty()
    }
    /// Describe the peer, queue depth, pressure and closure state under one lock.
    pub(crate) fn integration_failure_context(&self) -> String {
        let retained = self.retained.lock().expect("connection output");
        format!(
            "input_epoch={}; pressure={:?}; queued={}; closed={}",
            retained.epoch,
            retained.pressure_observation,
            retained.records.len(),
            retained.closed
        )
    }
    /// Attach a fresh shared output queue to a worker wakeup channel.
    pub(crate) fn new(outbound: mpsc::Sender<()>) -> Self {
        Self {
            outbound,
            retained: Arc::new(Mutex::new(Outbound::default())),
        }
    }

    /// Check both worker availability and explicit connection teardown.
    pub(crate) fn is_closed(&self) -> bool {
        self.outbound.is_closed() || self.retained.lock().expect("connection output").closed
    }
    /// Enqueue an intent while preserving ordered admission for annotation commands.
    pub fn send_intent(&mut self, intent: Intent) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::Intent(intent))
    }

    /// Return the disposition of a scheduled interaction subject to replacement and capacity.
    pub fn send_interaction(
        &mut self,
        interaction: ScheduledInteraction,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::Interaction(interaction))
    }

    /// Retain matching nonzero peer feedback, waking the worker when the receipt queue becomes
    /// nonempty.
    pub(crate) fn observe_presentation(
        &mut self,
        feedback: crate::generated::LivePresentationFeedback,
    ) -> bool {
        if self.outbound.is_closed() {
            return false;
        }
        let first = {
            let mut retained = self.retained.lock().expect("connection output");
            if retained.closed || feedback.peerepoch == 0 || retained.epoch != feedback.peerepoch {
                return false;
            }
            let first = retained.presentations.0.is_empty();
            retained.presentations.push(feedback);
            first
        };
        // Once awake, the socket owns continuation until the batch drains.
        !first || self.wake().is_ok()
    }

    /// Submit ordered mouse input for binding to the active epoch during flush.
    pub fn send_workspace_mouse(
        &mut self,
        mouse: crate::generated::WorkspaceMouse,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::Mouse(mouse))
    }

    /// Queue an integration request under ordinary capacity limits.
    pub(crate) fn send_integration_control(
        &mut self,
        receipt: crate::generated::IntegrationControlReceipt,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::IntegrationControl(
            crate::generated::IntegrationControl {
                protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
                receipt,
            },
        ))
    }

    /// Await space below the ordinary threshold or fail when the connection closes.
    pub async fn writable(self) -> Result<(), OutboundSendError> {
        iced::futures::future::poll_fn(|context| {
            let mut retained = self.retained.lock().expect("connection output");
            if self.outbound.is_closed() || retained.closed {
                return std::task::Poll::Ready(Err(OutboundSendError::Closed));
            }
            if retained.records.len() < OUTBOUND_CAPACITY {
                return std::task::Poll::Ready(Ok(()));
            }
            retained.writable = Some(context.waker().clone());
            std::task::Poll::Pending
        })
        .await
    }
    /// Register a nonzero input peer and reject changes on an established connection.
    pub(crate) fn bind_input_epoch(&self, input_epoch: u64) -> Result<(), String> {
        let _previous = {
            let mut retained = self.retained.lock().expect("connection output");
            if input_epoch == 0 || retained.closed {
                return Err("workspace input peer is unavailable".into());
            }
            if retained.epoch != 0 && retained.epoch != input_epoch {
                return Err("workspace input peer changed on an established connection".into());
            }
            std::mem::replace(&mut retained.epoch, input_epoch)
        };
        #[cfg(target_arch = "wasm32")]
        crate::presentation_surface::set_workspace_receipt_peer(_previous, input_epoch);
        Ok(())
    }
    /// Returns whether the socket must arrange a further receipt turn.
    pub(crate) fn flush(
        &self,
        presentation_capacity: impl FnOnce() -> usize,
        mut send: impl FnMut(&[u8]) -> Result<(), String>,
    ) -> Result<bool, String> {
        let mut retained = self.retained.lock().expect("connection output");
        let before = retained.records.len();
        let result = (|| {
            if retained.closed {
                return Err("browser connection is closed".into());
            }
            // Before Bootstrap, retain the entire FIFO: later document commands
            // cannot pass mouse records awaiting this connection's peer identity.
            if retained.epoch == 0 {
                return Ok(false);
            }
            while let Some(record) = retained.records.pop_front() {
                let owned;
                let (endpoint, bytes) = match record {
                    OutboundRecord::Mouse(mut mouse) => {
                        mouse.peerepoch = retained.epoch;
                        let Outbound {
                            scratch, encoded, ..
                        } = &mut *retained;
                        crate::generated::encode_workspace_mouse_into(&mouse, scratch, encoded)
                            .map_err(|error| error.to_string())?;
                        (
                            crate::generated::workspace_mouse_endpoint(mouse.source),
                            encoded.as_slice(),
                        )
                    }
                    OutboundRecord::Interaction(interaction) => {
                        let endpoint = interaction.record.endpoint_id;
                        owned = interaction.encode().map_err(|error| error.to_string())?;
                        (Some(endpoint), owned.as_slice())
                    }
                    OutboundRecord::Intent(intent) => {
                        owned = intent.encode().map_err(|error| error.to_string())?;
                        (None, owned.as_slice())
                    }
                    OutboundRecord::IntegrationControl(control) => {
                        owned = control.encode().map_err(|error| error.to_string())?;
                        (None, owned.as_slice())
                    }
                };
                send(bytes)?;
                if let Some(submitted) = endpoint.and_then(|id| retained.submission(id)) {
                    *submitted = true;
                }
            }
            if let Some((sequence, admitted, false)) = retained.pressure_observation
                && admitted > OUTBOUND_CAPACITY
            {
                let record = crate::generated::IntegrationControl {
                    protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
                    receipt: crate::generated::IntegrationControlReceipt {
                        kind: crate::generated::IntegrationControlKind::PressureEntered,
                        sequence,
                        progress: 0,
                        failureline: 0,
                        failure: String::new(),
                        readgeneration: 0,
                        compiledindex: 0,
                    },
                };
                send(&record.encode().map_err(|error| error.to_string())?)?;
                retained.pressure_observation = Some((sequence, admitted, true));
            }
            if retained.presentations.0.is_empty() {
                return Ok(false);
            }
            for _ in 0..presentation_capacity().min(MAX_PRESENTATION_BURST) {
                let Some(feedback) = retained.presentations.pop() else {
                    break;
                };
                let Outbound {
                    scratch, encoded, ..
                } = &mut *retained;
                crate::generated::encode_live_ObservePresentation_into(&feedback, scratch, encoded)
                    .map_err(|error| error.to_string())?;
                send(encoded)?;
            }
            Ok(!retained.presentations.0.is_empty())
        })();
        if retained.records.len() < before {
            if let Some(waker) = retained.writable.take() {
                waker.wake();
            }
        }
        result
    }
    /// Invalidate the peer, discard retained output and wake any blocked producer and worker.
    pub(crate) fn close(&self) {
        let _previous = {
            let mut retained = self.retained.lock().expect("connection output");
            if retained.closed {
                return;
            }
            retained.closed = true;
            retained.records.clear();
            retained.presentations.0.clear();
            if let Some(waker) = retained.writable.take() {
                waker.wake();
            }
            std::mem::take(&mut retained.epoch)
        };
        #[cfg(target_arch = "wasm32")]
        if _previous != 0 {
            crate::presentation_surface::set_workspace_receipt_peer(_previous, 0);
        }
        let _ = self.outbound.clone().try_send(());
    }
    /// Signal the worker, treating an already pending notification as success.
    fn wake(&mut self) -> Result<(), OutboundSendError> {
        match self.outbound.try_send(()) {
            Ok(()) => Ok(()),
            Err(error) if error.is_full() => Ok(()),
            Err(_) => Err(OutboundSendError::Closed),
        }
    }
    /// Apply admission policy under the queue lock, closing on allocation failure for ordered
    /// input.
    fn send(&mut self, record: OutboundRecord) -> Result<SendDisposition, OutboundSendError> {
        /// Select the queue operation from record type, endpoint and adjacent traffic.
        enum Admission {
            /// Require an available slot below the ordinary threshold.
            Ordinary,
            /// Overwrite the adjacent same-endpoint interaction without growing the queue.
            Replace,
            /// Preserve annotation intent ordering even above the ordinary threshold.
            OrderedDocument,
            /// Retain pointer ordering and count admitted samples toward pressure observation.
            Mouse,
        }
        {
            let mut retained = self.retained.lock().expect("connection output");
            if retained.closed || self.outbound.is_closed() {
                return Err(OutboundSendError::Closed);
            }
            let full = retained.records.len() >= OUTBOUND_CAPACITY;
            let admission = match &record {
                OutboundRecord::Interaction(next) => {
                    if next.replaceable
                        && let Some(OutboundRecord::Interaction(previous)) = retained.records.back()
                        && previous.record.endpoint_id == next.record.endpoint_id
                    {
                        Admission::Replace
                    } else if full {
                        return Ok(SendDisposition::Dropped);
                    } else {
                        Admission::Ordinary
                    }
                }
                OutboundRecord::Mouse(_) => Admission::Mouse,
                OutboundRecord::Intent(intent)
                    if crate::generated::decode_application_intent_endpoint(intent.endpoint_id)
                        .is_some_and(|endpoint| {
                            crate::generated::application_intent_system(endpoint)
                                == crate::generated::ApplicationSystem::Annotation
                        }) =>
                {
                    Admission::OrderedDocument
                }
                OutboundRecord::Intent(_) | OutboundRecord::IntegrationControl(_) => {
                    Admission::Ordinary
                }
            };
            if matches!(admission, Admission::Replace) {
                *retained.records.back_mut().expect("adjacent interaction") = record;
            } else {
                let ordered = matches!(admission, Admission::OrderedDocument | Admission::Mouse);
                if !ordered && full {
                    return Err(OutboundSendError::Capacity);
                }
                if retained.records.try_reserve(1).is_err() {
                    drop(retained);
                    if ordered {
                        self.close();
                    }
                    return Err(OutboundSendError::Allocation);
                }
                retained.records.push_back(record);
                if matches!(admission, Admission::Mouse)
                    && let Some((_, admitted, _)) = retained.pressure_observation.as_mut()
                {
                    *admitted = admitted.saturating_add(1);
                }
            }
        }
        self.wake()?;
        Ok(SendDisposition::Queued)
    }
}

#[cfg(test)]
pub(crate) struct Capture {
    connection: Connection,
    _wake: mpsc::Receiver<()>,
    records: VecDeque<ClientRecord>,
}
#[cfg(test)]
impl Connection {
    pub(crate) fn capture_output(&self, output: &mut Vec<Vec<u8>>) -> Result<bool, String> {
        self.flush(
            || 4,
            |bytes| {
                output.push(bytes.to_vec());
                Ok(())
            },
        )
    }

    pub(crate) fn test_channel() -> (Self, Capture) {
        Self::test_channel_with_epoch(1)
    }

    pub(crate) fn test_channel_with_epoch(input_epoch: u64) -> (Self, Capture) {
        let (sender, receiver) = mpsc::channel(1);
        let connection = Self::new(sender);
        connection.bind_input_epoch(input_epoch).unwrap();
        let capture = Capture {
            connection: connection.clone(),
            _wake: receiver,
            records: Default::default(),
        };
        (connection, capture)
    }
}
#[cfg(test)]
impl Capture {
    #[track_caller]
    pub(crate) fn next_record(&mut self) -> Option<ClientRecord> {
        self.connection
            .flush(
                || 4,
                |bytes| {
                    self.records
                        .push_back(ClientRecord::decode(bytes).map_err(|error| error.to_string())?);
                    Ok(())
                },
            )
            .expect("flush and decode outbound records");
        self.records.pop_front()
    }

    #[track_caller]
    pub(crate) fn expect_empty(&mut self) {
        if let Some(record) = self.next_record() {
            panic!("unexpected outbound record {record:?}");
        }
    }

    #[track_caller]
    pub(crate) fn expect_closed(&self) {
        assert!(self.connection.is_closed() && self.records.is_empty());
    }

    #[track_caller]
    pub(crate) fn expect_intent(
        &mut self,
        expected: crate::generated::ApplicationIntentEndpoint,
    ) -> Intent {
        let record = self.next_record();
        let Some(ClientRecord::Intent(intent)) = record else {
            panic!("expected {expected:?}, got {record:?}");
        };
        assert_eq!(
            crate::generated::decode_application_intent_endpoint(intent.endpoint_id),
            Some(expected)
        );
        intent
    }

    /// Consume the full window. Each allowed request may occur at most once,
    /// in any order. Callers check which of those requests must be present.
    #[track_caller]
    pub(crate) fn take_unique_intents<const N: usize>(
        &mut self,
        allowed: [crate::generated::ApplicationIntentEndpoint; N],
    ) -> [Option<Intent>; N] {
        let mut received = std::array::from_fn(|_| None);
        while let Some(record) = self.next_record() {
            let ClientRecord::Intent(intent) = record else {
                panic!("expected only {allowed:?}, got {record:?}");
            };
            let endpoint = crate::generated::decode_application_intent_endpoint(intent.endpoint_id)
                .expect("decoded intent endpoint");
            let Some(index) = allowed.iter().position(|&id| id == endpoint) else {
                panic!("expected only {allowed:?}, got {endpoint:?}");
            };
            assert!(
                received[index].replace(intent).is_none(),
                "duplicate {endpoint:?}"
            );
        }
        received
    }

    #[track_caller]
    pub(crate) fn expect_request<I: crate::generated::request::Intent>(
        &mut self,
        expected: I,
    ) -> u64 {
        let actual = self.expect_intent(I::ENDPOINT);
        let correlation = actual.correlation;
        let expected = expected.encode(correlation);
        // Positive signed and unsigned integers share one CBOR representation.
        assert_eq!(actual.encode().unwrap(), expected.record.encode().unwrap());
        self.expect_empty();
        correlation
    }
}

#[cfg(test)]
pub(crate) fn presentation_fixture(index: u64) -> crate::generated::LivePresentationFeedback {
    crate::generated::LivePresentationFeedback {
        capturesession: 8,
        productrevision: index,
        publication: index + 100,
        monotonicns: index * 10,
        status: crate::generated::LivePresentationStatus::Presented,
        peerepoch: 3,
        texture: index,
        firstobservedns: index * 10,
        lastobservedns: index * 10 + 1,
        surface: 1,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn interaction_opcodes_cover_only_valid_dense_endpoint_identities() {
        use crate::generated::{INTERACTION_COUNT, interaction_endpoint, interaction_opcode};
        for opcode in 0..INTERACTION_COUNT {
            let endpoint = interaction_endpoint(opcode as u64).unwrap();
            assert_eq!(interaction_opcode(endpoint), Some(opcode));
        }
        assert_eq!(interaction_endpoint(INTERACTION_COUNT as u64), None);
        assert_eq!(interaction_endpoint(u64::MAX), None);
        for endpoint in [0, u64::MAX, crate::generated::ENDPOINT_Explore_Open] {
            assert_eq!(interaction_opcode(endpoint), None);
            let record = crate::generated::Interaction {
                endpoint_id: endpoint,
                value: crate::application_codec::ByteBuffer(vec![]),
            };
            assert!(record.encode().is_err());
        }
        let mut viewport = viewport(0).record;
        let mut bytes = viewport.encode().unwrap();
        assert_eq!(
            viewport.endpoint_id,
            crate::generated::ENDPOINT_Explore_UpdateViewport
        );
        assert_eq!(
            ClientRecord::decode(&bytes).unwrap(),
            ClientRecord::Interaction(viewport.clone())
        );
        let normalized = crate::protocol::decode_envelope(&bytes).unwrap();
        assert_eq!(normalized.kind, crate::generated::Interaction::CLIENT_KIND);
        assert_eq!(normalized.payload, viewport.client_value());
        let named =
            crate::protocol::encode_envelope(&normalized.kind, &normalized.payload).unwrap();
        assert!(ClientRecord::decode(&named).is_err());
        assert!(ClientRecord::decode(&bytes[..bytes.len() - 1]).is_err());
        bytes.push(0xf6);
        assert!(ClientRecord::decode(&bytes).is_err());

        use crate::application_codec::Value;
        let unknown = Value::Array(vec![
            Value::Unsigned(INTERACTION_COUNT as u64),
            Value::Bytes(viewport.value.0.clone()),
        ]);
        bytes.clear();
        crate::protocol::cbor::encode_value(&unknown, &mut bytes).unwrap();
        assert!(ClientRecord::decode(&bytes).is_err());
        for invalid in [vec![], vec![0x81], vec![0x80, 0], vec![0xff]] {
            viewport.value.0 = invalid;
            assert!(ClientRecord::decode(&viewport.encode().unwrap()).is_err());
        }
    }

    fn viewport(firstrow: u32) -> ScheduledInteraction {
        crate::generated::encode_explore_UpdateViewport(crate::generated::ExploreViewportUpdate {
            viewport: crate::generated::ExploreViewport {
                extent: crate::generated::VisualExtent {
                    width: 64,
                    height: 64,
                },
                firstrow,
                rowcount: 1,
                columns: 1,
            },
        })
        .unwrap()
    }

    #[test]
    fn full_queue_replaces_only_adjacent_matching_interactions_and_wakes_on_partial_drain() {
        use crate::generated::{
            ENDPOINT_Explore_UpdateViewport, ENDPOINT_Live_ObservePresentation,
        };
        use std::task::{Context, Poll};
        let receipt = crate::generated::IntegrationControlReceipt {
            kind: crate::generated::IntegrationControlKind::PressureEntered,
            sequence: 3,
            progress: 0,
            failureline: 0,
            failure: String::new(),
            readgeneration: 0,
            compiledindex: 0,
        };
        let (mut connection, _capture) = Connection::test_channel_with_epoch(3);
        let prior = viewport(1);
        let later = viewport(2);
        let mut mouse =
            crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Cancel, None);
        mouse.source = crate::generated::PresentationSourceKind::Explore;
        mouse.peerepoch = 3;
        let command = crate::generated::encode_annotation_Stop(1).record;
        let control = crate::generated::IntegrationControl {
            protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
            receipt: receipt.clone(),
        };
        let mut expected = Vec::new();
        for index in 0..=3 {
            connection.send_interaction(prior.clone()).unwrap();
            expected.push(prior.encode().unwrap());
            match index {
                0 => {
                    connection.send_workspace_mouse(mouse.clone()).unwrap();
                    expected.push(
                        crate::generated::encode_workspace_mouse(mouse.clone())
                            .unwrap()
                            .encode()
                            .unwrap(),
                    );
                }
                1 => {
                    connection.send_intent(command.clone()).unwrap();
                    expected.push(command.clone().encode().unwrap());
                }
                2 => {
                    connection
                        .send_integration_control(receipt.clone())
                        .unwrap();
                    expected.push(control.encode().unwrap());
                }
                _ => {}
            }
        }
        while expected.len() < OUTBOUND_CAPACITY - 1 {
            connection.send_intent(command.clone()).unwrap();
            expected.push(command.clone().encode().unwrap());
        }
        connection.send_interaction(prior).unwrap();
        assert_eq!(
            connection.send_interaction(later.clone()),
            Ok(SendDisposition::Queued)
        );
        expected.push(later.encode().unwrap());
        let mut fixed = later.clone();
        fixed.replaceable = false;
        assert_eq!(
            connection.send_interaction(fixed),
            Ok(SendDisposition::Dropped)
        );
        let other =
            crate::generated::encode_live_ObservePresentation(presentation_fixture(1)).unwrap();
        assert_eq!(
            connection.send_interaction(other),
            Ok(SendDisposition::Dropped)
        );
        assert_eq!(
            connection.send_integration_control(receipt),
            Err(OutboundSendError::Capacity)
        );
        connection.send_workspace_mouse(mouse.clone()).unwrap();
        expected.push(
            crate::generated::encode_workspace_mouse(mouse)
                .unwrap()
                .encode()
                .unwrap(),
        );
        assert_eq!(
            connection.send_interaction(later),
            Ok(SendDisposition::Dropped)
        );
        let mut writable = std::pin::pin!(connection.clone().writable());
        let waker = iced::futures::task::noop_waker();
        let mut context = Context::from_waker(&waker);
        assert!(writable.as_mut().poll(&mut context).is_pending());
        let mut actual = Vec::new();
        let failed = connection.flush(
            || 4,
            |bytes| {
                actual.push(bytes.to_vec());
                if actual.len() == 2 {
                    Err("socket failure".into())
                } else {
                    Ok(())
                }
            },
        );
        assert_eq!(failed, Err("socket failure".into()));
        assert_eq!(writable.as_mut().poll(&mut context), Poll::Ready(Ok(())));
        assert!(connection.take_interaction_submission(ENDPOINT_Explore_UpdateViewport));
        assert!(!connection.take_interaction_submission(crate::generated::ENDPOINT_Explore_Input));
        assert!(connection.observe_presentation(presentation_fixture(2)));
        connection.capture_output(&mut actual).unwrap();
        expected.push(
            crate::generated::encode_live_ObservePresentation(presentation_fixture(2))
                .unwrap()
                .encode()
                .unwrap(),
        );
        assert_eq!(actual, expected);
        assert!(!connection.take_interaction_submission(ENDPOINT_Live_ObservePresentation));
    }

    #[test]
    fn paused_presentation_consumer_bounds_receipts_and_preserves_ordinary_input_priority() {
        use crate::generated::{LivePresentationFeedback, LivePresentationStatus};
        let (mut connection, _capture) = Connection::test_channel_with_epoch(3);
        for index in 1..=301 {
            connection.observe_presentation(presentation_fixture(index));
        }
        let command = crate::generated::encode_annotation_Stop(1).record;
        let expected_command = command.clone().encode().unwrap();
        connection.send_intent(command).unwrap();
        let mut sent = Vec::new();
        connection
            .flush(
                || 0,
                |bytes| {
                    sent.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
        assert_eq!(sent, vec![expected_command]);
        let (count, first) = {
            let retained = connection.retained.lock().unwrap();
            let pending = &retained.presentations.0;
            (pending.len(), pending.front().unwrap().clone())
        };
        assert_eq!(count, 47);
        assert_eq!(first.status, LivePresentationStatus::Lost);
        assert_eq!(first.publication, 0);
        assert_eq!((first.firstobservedns, first.lastobservedns), (10, 2551));
        sent.clear();
        connection
            .flush(
                || usize::MAX,
                |bytes| {
                    sent.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
        assert_eq!(sent.len(), 4);
        assert_eq!(
            sent[0],
            crate::generated::encode_live_ObservePresentation(first)
                .unwrap()
                .encode()
                .unwrap()
        );
        assert_eq!(
            connection.retained.lock().unwrap().presentations.0.len(),
            count - 4
        );
        let largest = LivePresentationFeedback {
            capturesession: u64::MAX,
            productrevision: u64::MAX,
            publication: u64::MAX,
            monotonicns: u64::MAX,
            peerepoch: u64::MAX,
            texture: u64::MAX,
            firstobservedns: u64::MAX,
            lastobservedns: u64::MAX,
            surface: u32::MAX,
            ..presentation_fixture(1)
        };
        assert!(
            crate::generated::encode_live_ObservePresentation(largest)
                .unwrap()
                .encode()
                .unwrap()
                .len()
                <= PRESENTATION_RECORD_BYTES as usize
        );
        // A delayed callback for a retired surface can be last in a full queue.
        let mut mixed = PresentationReceipts::default();
        for index in 1..=128 {
            let mut sample = presentation_fixture(index);
            if index == 127 {
                sample.surface = 2;
                sample.capturesession = 9;
            }
            mixed.push(sample);
        }
        mixed.push(presentation_fixture(129));
        let loss = mixed.pop().unwrap();
        assert_eq!(
            (loss.surface, loss.capturesession, loss.texture),
            (2, 9, 127)
        );
        assert_eq!((loss.firstobservedns, loss.lastobservedns), (1270, 1271));
        connection.close();
        assert!(
            connection
                .retained
                .lock()
                .unwrap()
                .presentations
                .0
                .is_empty()
        );
    }

    #[test]
    fn interaction_episode_rearms_only_after_successful_wire_submission() {
        let source = crate::generated::PresentationSourceKind::Annotation;
        let endpoint = crate::generated::workspace_mouse_endpoint(source).unwrap();
        let (mut connection, _capture) = Connection::test_channel();
        let mut mouse =
            crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Cancel, None);
        mouse.source = source;
        connection.send_workspace_mouse(mouse.clone()).unwrap();
        assert!(!connection.take_interaction_submission(endpoint));
        assert!(
            connection
                .flush(|| 4, |_| Err("failed socket write".into()))
                .is_err()
        );
        assert!(!connection.take_interaction_submission(endpoint));
        connection.send_workspace_mouse(mouse).unwrap();
        connection.flush(|| 4, |_| Ok(())).unwrap();
        assert!(connection.take_interaction_submission(endpoint));
        assert!(!connection.take_interaction_submission(endpoint));
        assert!(!connection.take_interaction_submission(u64::MAX));
    }

    #[test]
    fn mouse_pressure_keeps_every_record_and_document_command_in_order() {
        let (sender, _receiver) = mpsc::channel(1);
        let mut connection = Connection::new(sender);
        let mut expected = Vec::new();
        for index in 0..1024 {
            let mut mouse = crate::workspace_input::record(
                crate::generated::WorkspaceMouseKind::Motion,
                Some(crate::generated::WorkspacePoint {
                    x: index as f32 + 0.25,
                    y: 0.125,
                }),
            );
            mouse.source = crate::generated::PresentationSourceKind::Annotation;
            mouse.documentepoch = 2;
            connection.send_workspace_mouse(mouse.clone()).unwrap();
            mouse.peerepoch = 1;
            expected.push(
                crate::generated::encode_workspace_mouse(mouse)
                    .unwrap()
                    .encode()
                    .unwrap(),
            );
            if index == 500 {
                let command = crate::generated::encode_annotation_Stop(1).record;
                expected.push(command.clone().encode().unwrap());
                connection.send_intent(command).unwrap();
            }
        }
        let mut actual = Vec::new();
        connection.capture_output(&mut actual).unwrap();
        assert!(actual.is_empty());
        connection.bind_input_epoch(1).unwrap();
        connection.capture_output(&mut actual).unwrap();
        assert_eq!(actual, expected);
        // Established connections keep the same reusable FIFO and encoder.
        let mut mouse =
            crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Cancel, None);
        mouse.source = crate::generated::PresentationSourceKind::Annotation;
        connection.send_workspace_mouse(mouse.clone()).unwrap();
        mouse.peerepoch = 1;
        expected.push(
            crate::generated::encode_workspace_mouse(mouse)
                .unwrap()
                .encode()
                .unwrap(),
        );
        connection.capture_output(&mut actual).unwrap();
        assert_eq!(actual, expected);
    }

    #[test]
    fn bootstrap_binds_only_its_connection_and_keeps_an_established_epoch() {
        let (sender, _old_receiver) = mpsc::channel(1);
        let mut old = Connection::new(sender);
        let mut mouse =
            crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Press, None);
        mouse.source = crate::generated::PresentationSourceKind::Explore;
        old.send_workspace_mouse(mouse.clone()).unwrap();
        old.close();
        assert_eq!(
            old.send_workspace_mouse(mouse.clone()),
            Err(OutboundSendError::Closed)
        );
        let mut old_records = Vec::new();
        assert!(old.capture_output(&mut old_records).is_err());
        assert!(old_records.is_empty());

        let (sender, _new_receiver) = mpsc::channel(1);
        let mut replacement = Connection::new(sender);
        mouse.kind = crate::generated::WorkspaceMouseKind::Motion;
        mouse.point = Some(crate::generated::WorkspacePoint { x: 7.25, y: 9.125 });
        mouse.peerepoch = 999; // Capture never chooses a connection's peer identity.
        replacement.send_workspace_mouse(mouse.clone()).unwrap();
        assert!(old.bind_input_epoch(8).is_err());
        assert!(replacement.bind_input_epoch(0).is_err());
        replacement.bind_input_epoch(8).unwrap();
        replacement.bind_input_epoch(8).unwrap();
        assert!(replacement.bind_input_epoch(9).is_err());
        let mut actual = Vec::new();
        replacement.capture_output(&mut actual).unwrap();
        mouse.peerepoch = 8;
        assert_eq!(
            actual,
            vec![
                crate::generated::encode_workspace_mouse(mouse)
                    .unwrap()
                    .encode()
                    .unwrap()
            ]
        );
    }

    #[test]
    fn ordinary_capacity_and_connection_closure_are_explicit() {
        let (mut connection, _capture) = Connection::test_channel();
        for correlation in 1..=OUTBOUND_CAPACITY as u64 {
            connection
                .send_intent(Intent {
                    correlation,
                    endpoint_id: 1,
                    fields: Vec::new(),
                })
                .unwrap();
        }
        assert_eq!(
            connection.send_intent(Intent {
                correlation: 65,
                endpoint_id: 1,
                fields: Vec::new()
            }),
            Err(OutboundSendError::Capacity)
        );
        connection.close();
        assert_eq!(
            connection.send_intent(Intent {
                correlation: 66,
                endpoint_id: 1,
                fields: Vec::new()
            }),
            Err(OutboundSendError::Closed)
        );
    }
}
