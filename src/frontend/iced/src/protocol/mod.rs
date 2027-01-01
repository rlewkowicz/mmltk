//! Decode native records for the presentation model and encode outbound requests.
//! Views receive typed state after the model installs the decoded data.

/// Reads and writes CBOR values for browser records and workspace image metadata.
pub(crate) mod cbor;
/// Adapts generated requests to the outbound queue and compact interaction encoder.
pub mod client_records;
/// Checks record semantics and prepares typed server messages for transport.
mod records;

pub use cbor::{Envelope, ProtocolError, decode_envelope, encode_envelope, encoded_len, object};
pub(crate) use cbor::{validate_client_dynamic_value, validate_server_dynamic_value};
pub use records::{
    ApplicationError, Bootstrap, IntentReply, ServerRecord, SystemEvent, decode_server,
};
