use crate::protocol::ProtocolError;
use crate::protocol::client_records::{Intent, ScheduledInteraction};
use futures_channel::mpsc;
use std::collections::VecDeque;
use std::fmt;
use std::sync::{Arc, Mutex};

const OUTBOUND_CAPACITY: usize = 64;

pub(crate) const MAX_PRESENTATION_BURST: usize = 4;
pub(crate) const PRESENTATION_RECORD_BYTES: u32 = 256;

/// Independent scalar receipts, including the observed extent of a dropped batch.
#[derive(Debug)]
struct PresentationReceipts(VecDeque<crate::generated::LivePresentationFeedback>);
impl Default for PresentationReceipts {
    fn default() -> Self {
        Self(VecDeque::with_capacity(Self::CAPACITY))
    }
}
impl PresentationReceipts {
    const CAPACITY: usize = 128;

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
            self.0.push_back(loss);
        }
        self.0.push_back(receipt);
    }
    fn pop(&mut self) -> Option<crate::generated::LivePresentationFeedback> {
        self.0.pop_front()
    }
}

#[derive(Debug)]
struct Outbound {
    records: VecDeque<OutboundRecord>,
    presentations: PresentationReceipts,
    closed: bool,
    epoch: u64,
    writable: Option<std::task::Waker>,
    adjacent_record: bool,
    pressure_observation: Option<(u64, usize, bool)>,
    scratch: Vec<u8>,
    encoded: Vec<u8>,
    submitted_interactions: Vec<(u64, bool)>,
}
impl Default for Outbound {
    fn default() -> Self {
        Self {
            records: VecDeque::with_capacity(OUTBOUND_CAPACITY),
            presentations: PresentationReceipts::default(),
            closed: false,
            epoch: 0,
            writable: None,
            adjacent_record: false,
            pressure_observation: None,
            scratch: Vec::new(),
            encoded: Vec::new(),
            submitted_interactions: (0..)
                .map_while(crate::generated::interaction_endpoint)
                .map(|endpoint| (endpoint, false))
                .collect(),
        }
    }
}
impl Outbound {
    fn submitted(&mut self, endpoint: u64) {
        if let Some((_, submitted)) = self
            .submitted_interactions
            .iter_mut()
            .find(|(candidate, _)| *candidate == endpoint)
        {
            *submitted = true;
        }
    }
    fn record_count(&self) -> usize {
        self.records.len()
    }
}

#[derive(Debug)]
pub(crate) enum OutboundRecord {
    Wake,
    Intent(Intent),
    Interaction(ScheduledInteraction),
    Mouse(crate::generated::WorkspaceMouse),
    IntegrationControl(crate::generated::IntegrationControl),
}

impl OutboundRecord {
    pub(crate) fn encode(self) -> Result<Vec<u8>, ProtocolError> {
        match self {
            Self::Wake => Err(ProtocolError("input wake is not a wire record".into())),
            Self::Intent(value) => value.encode(),
            Self::Interaction(value) => value.encode(),
            Self::Mouse(value) => crate::generated::encode_workspace_mouse(value)?.encode(),
            Self::IntegrationControl(value) => value.encode(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SendDisposition {
    Queued,
    Dropped,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OutboundSendError {
    Closed,
    Capacity,
    Allocation,
}

impl fmt::Display for OutboundSendError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(match self {
            Self::Closed => "browser connection is closed",
            Self::Capacity => "outbound capacity is exhausted",
            Self::Allocation => "retained input allocation failed",
        })
    }
}

impl std::error::Error for OutboundSendError {}

#[derive(Debug, Clone)]
pub struct Connection {
    outbound: mpsc::Sender<OutboundRecord>,
    retained: Arc<Mutex<Outbound>>,
}

impl Connection {
    pub(crate) fn take_interaction_submission(&self, endpoint: u64) -> bool {
        self.retained
            .lock()
            .expect("connection output")
            .submitted_interactions
            .iter_mut()
            .find(|(candidate, _)| *candidate == endpoint)
            .is_some_and(|(_, submitted)| std::mem::take(submitted))
    }
    pub(crate) fn observe_integration_pressure(&self, sequence: u64) {
        self.retained
            .lock()
            .expect("connection output")
            .pressure_observation = Some((sequence, 0, false));
    }
    pub(crate) fn integration_pressure_settled(&self) -> bool {
        let retained = self.retained.lock().expect("connection output");
        retained
            .pressure_observation
            .is_some_and(|(_, _, entered)| entered)
            && retained.records.is_empty()
    }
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
    pub(crate) fn new(outbound: mpsc::Sender<OutboundRecord>) -> Self {
        Self {
            outbound,
            retained: Arc::new(Mutex::new(Outbound::default())),
        }
    }

    pub(crate) fn is_closed(&self) -> bool {
        self.outbound.is_closed() || self.retained.lock().expect("connection output").closed
    }
    fn require_open(&self) -> Result<(), OutboundSendError> {
        if self.is_closed() {
            Err(OutboundSendError::Closed)
        } else {
            Ok(())
        }
    }
    pub fn send_intent(&mut self, intent: Intent) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::Intent(intent), false)
    }

    pub fn send_interaction(
        &mut self,
        interaction: ScheduledInteraction,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.send(OutboundRecord::Interaction(interaction), true)
    }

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

    pub fn send_workspace_mouse(
        &mut self,
        mouse: crate::generated::WorkspaceMouse,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.require_open()?;
        {
            let mut retained = self.retained.lock().expect("connection output");
            if retained.records.try_reserve(1).is_err() {
                drop(retained);
                self.close();
                return Err(OutboundSendError::Allocation);
            }
            retained.records.push_back(OutboundRecord::Mouse(mouse));
            if let Some((_, admitted, _)) = retained.pressure_observation.as_mut() {
                *admitted = admitted.saturating_add(1);
            }
            retained.adjacent_record = false;
        }
        self.wake()?;
        Ok(SendDisposition::Queued)
    }

    pub(crate) fn send_integration_control(
        &mut self,
        receipt: crate::generated::IntegrationControlReceipt,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.send(
            OutboundRecord::IntegrationControl(crate::generated::IntegrationControl {
                protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
                receipt,
            }),
            false,
        )
    }

    pub async fn writable(self) -> Result<(), OutboundSendError> {
        self.require_open()?;
        iced::futures::future::poll_fn(|context| {
            let mut retained = self.retained.lock().expect("connection output");
            if self.outbound.is_closed() || retained.closed {
                return std::task::Poll::Ready(Err(OutboundSendError::Closed));
            }
            if retained.record_count() < OUTBOUND_CAPACITY {
                return std::task::Poll::Ready(Ok(()));
            }
            retained.writable = Some(context.waker().clone());
            std::task::Poll::Pending
        })
        .await
    }
    pub(crate) fn observe(&self, record: &crate::protocol::ServerRecord) -> Result<(), String> {
        let mut retained = self.retained.lock().expect("connection output");
        if let crate::protocol::ServerRecord::Bootstrap(bootstrap) = record {
            if bootstrap.input_epoch == 0 {
                return Err("workspace input peer is unavailable".into());
            }
            if retained.epoch != 0 && retained.epoch != bootstrap.input_epoch {
                return Err("workspace input peer changed on an established connection".into());
            }
            let _previous = std::mem::replace(&mut retained.epoch, bootstrap.input_epoch);
            drop(retained);
            #[cfg(target_arch = "wasm32")]
            crate::presentation_surface::set_workspace_peer(_previous, bootstrap.input_epoch);
        }
        Ok(())
    }
    /// Returns whether the socket must arrange a further receipt turn.
    pub(crate) fn flush(
        &self,
        presentation_capacity: impl FnOnce() -> usize,
        mut send: impl FnMut(&[u8]) -> Result<(), String>,
    ) -> Result<bool, String> {
        let mut retained = self.retained.lock().expect("connection output");
        let before = retained.record_count();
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
                if let OutboundRecord::Mouse(mut mouse) = record {
                    mouse.peerepoch = retained.epoch;
                    let Outbound {
                        scratch, encoded, ..
                    } = &mut *retained;
                    crate::generated::encode_workspace_mouse_into(&mouse, scratch, encoded)
                        .map_err(|error| error.to_string())?;
                    send(encoded)?;
                    if let Some(endpoint) = crate::generated::workspace_mouse_endpoint(mouse.source)
                    {
                        retained.submitted(endpoint);
                    }
                } else {
                    let endpoint = match &record {
                        OutboundRecord::Interaction(interaction) => {
                            Some(interaction.record.endpoint_id)
                        }
                        _ => None,
                    };
                    send(&record.encode().map_err(|error| error.to_string())?)?;
                    if let Some(endpoint) = endpoint {
                        retained.submitted(endpoint);
                    }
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
        if retained.record_count() < before {
            if let Some(waker) = retained.writable.take() {
                waker.wake();
            }
        }
        result
    }
    pub(crate) fn close(&self) {
        let _previous = {
            let mut retained = self.retained.lock().expect("connection output");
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
            crate::presentation_surface::set_workspace_peer(_previous, 0);
        }
        let _ = self.outbound.clone().try_send(OutboundRecord::Wake);
    }
    fn wake(&mut self) -> Result<(), OutboundSendError> {
        match self.outbound.try_send(OutboundRecord::Wake) {
            Ok(()) => Ok(()),
            Err(error) if error.is_full() => Ok(()),
            Err(_) => Err(OutboundSendError::Closed),
        }
    }
    fn send(
        &mut self,
        record: OutboundRecord,
        transient: bool,
    ) -> Result<SendDisposition, OutboundSendError> {
        self.require_open()?;
        {
            let mut retained = self.retained.lock().expect("connection output");
            let replace = retained.adjacent_record
                && matches!((&record, retained.records.back()),
                (OutboundRecord::Interaction(next), Some(OutboundRecord::Interaction(prior)))
                    if next.replaceable && prior.record.endpoint_id == next.record.endpoint_id);
            if replace {
                *retained.records.back_mut().expect("adjacent record") = record;
            } else {
                let ordered_document = matches!(&record, OutboundRecord::Intent(intent)
                    if crate::generated::decode_application_intent_endpoint(intent.endpoint_id)
                        .is_some_and(|endpoint| crate::generated::application_intent_system(endpoint)
                            == crate::generated::ApplicationSystem::Annotation));
                if !ordered_document && retained.record_count() >= OUTBOUND_CAPACITY {
                    return if transient {
                        Ok(SendDisposition::Dropped)
                    } else {
                        Err(OutboundSendError::Capacity)
                    };
                }
                if retained.records.try_reserve(1).is_err() {
                    drop(retained);
                    if ordered_document {
                        self.close();
                    }
                    return Err(OutboundSendError::Allocation);
                }
                retained.records.push_back(record);
                retained.adjacent_record = true;
            }
        }
        self.wake()?;
        Ok(SendDisposition::Queued)
    }
}

#[cfg(test)]
#[derive(Debug)]
pub(crate) enum CapturedRecord {
    Intent(Intent),
    Other,
}
#[cfg(test)]
pub(crate) struct Capture {
    connection: Connection,
    _wake: mpsc::Receiver<OutboundRecord>,
    records: std::collections::VecDeque<crate::protocol::Envelope>,
}
#[cfg(test)]
impl Connection {
    pub(crate) fn test_channel() -> (Self, Capture) {
        Self::test_channel_with_epoch(1)
    }

    pub(crate) fn test_channel_with_epoch(input_epoch: u64) -> (Self, Capture) {
        let (sender, receiver) = mpsc::channel(1);
        let connection = Self::new(sender);
        connection
            .observe(&crate::protocol::ServerRecord::Bootstrap(
                crate::protocol::Bootstrap {
                    schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
                    input_epoch,
                    snapshots: Vec::new(),
                },
            ))
            .unwrap();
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
    pub(crate) fn try_recv(&mut self) -> Result<CapturedRecord, String> {
        self.connection.flush(
            || 4,
            |bytes| {
                self.records.push_back(
                    crate::protocol::decode_envelope(bytes).map_err(|error| error.to_string())?,
                );
                Ok(())
            },
        )?;
        let envelope = self.records.pop_front().ok_or("no retained output")?;
        if envelope.kind != "Intent" {
            return Ok(CapturedRecord::Other);
        }
        let payload = envelope.payload;
        let fields = payload
            .field("fields")
            .unwrap()
            .array()
            .unwrap()
            .iter()
            .map(|field| crate::protocol::client_records::IntentField {
                field_id: field.field("field_id").unwrap().integer_u64().unwrap(),
                value: field.field("value").unwrap().clone(),
            })
            .collect();
        Ok(CapturedRecord::Intent(Intent {
            correlation: payload.field("correlation").unwrap().integer_u64().unwrap(),
            endpoint_id: payload.field("endpoint_id").unwrap().integer_u64().unwrap(),
            fields,
        }))
    }
}

#[cfg(test)]
pub(crate) fn presentation_fixture(index: u64) -> crate::generated::LivePresentationFeedback {
    crate::generated::LivePresentationFeedback {
        capturesession: 8,
        productrevision: index,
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
        connection
            .flush(
                || 4,
                |bytes| {
                    actual.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
        assert!(actual.is_empty());
        connection
            .observe(&crate::protocol::ServerRecord::Bootstrap(
                crate::protocol::Bootstrap {
                    schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
                    input_epoch: 1,
                    snapshots: Vec::new(),
                },
            ))
            .unwrap();
        connection
            .flush(
                || 4,
                |bytes| {
                    actual.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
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
        connection
            .flush(
                || 4,
                |bytes| {
                    actual.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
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
        assert!(
            old.flush(
                || 4,
                |bytes| {
                    old_records.push(bytes.to_vec());
                    Ok(())
                }
            )
            .is_err()
        );
        assert!(old_records.is_empty());

        let (sender, _new_receiver) = mpsc::channel(1);
        let mut replacement = Connection::new(sender);
        mouse.kind = crate::generated::WorkspaceMouseKind::Motion;
        mouse.point = Some(crate::generated::WorkspacePoint { x: 7.25, y: 9.125 });
        mouse.peerepoch = 999; // Capture never chooses a connection's peer identity.
        replacement.send_workspace_mouse(mouse.clone()).unwrap();
        let bootstrap = |input_epoch| {
            crate::protocol::ServerRecord::Bootstrap(crate::protocol::Bootstrap {
                schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
                input_epoch,
                snapshots: Vec::new(),
            })
        };
        assert!(replacement.observe(&bootstrap(0)).is_err());
        replacement.observe(&bootstrap(8)).unwrap();
        replacement.observe(&bootstrap(8)).unwrap();
        assert!(replacement.observe(&bootstrap(9)).is_err());
        let mut actual = Vec::new();
        replacement
            .flush(
                || 4,
                |bytes| {
                    actual.push(bytes.to_vec());
                    Ok(())
                },
            )
            .unwrap();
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
