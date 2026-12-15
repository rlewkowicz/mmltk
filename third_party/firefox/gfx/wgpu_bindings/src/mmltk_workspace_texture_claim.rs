/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

//! The private WebGPU texture-label representation of an acquired workspace
//! publication. The two endpoints share the format; the GPU parent owns admission.
use std::fmt;
use std::str::FromStr;

pub const PREFIX: &str = "mmltk-surface-v4/";
use super::{SourceSampling,SamplingIdentity,SAMPLING_TAG,SAMPLING_ENVELOPE_BYTES};

impl SourceSampling {
    pub fn binding_bytes(self) -> u64 { u64::from(self.range) }
    pub fn checked(self,width:u32,height:u32) -> Option<Self> {
        let row=width.checked_mul(if self.plane==0 {3} else {1})?;
        let span=height.checked_sub(1)?.checked_mul(self.pitch)?.checked_add(row)?;
        let needed=self.plane.checked_mul(2)?.checked_add(span)?;
        let range=self.offset.checked_add(self.bytes)?.checked_add(3)? & !3;
        (self.width==width && self.height==height && row!=0 && self.pitch>=row &&
            (self.plane==0 || self.plane>=span) && self.swap<=1 && needed==self.bytes && range==self.range).then_some(self)
    }
    #[cfg(not(target_arch="wasm32"))]
    pub fn encode(self, out:&mut Vec<u8>, identity:SamplingIdentity,metadata:&[u8]) {
        out.clear();
        out.reserve(metadata.len()+SAMPLING_ENVELOPE_BYTES);
        out.extend_from_slice(&identity.wire_bytes());
        out.extend_from_slice(&self.wire_bytes());
        out.extend_from_slice(metadata);
    }
    pub fn decode(bytes:&[u8],width:u32,height:u32,claim:TextureClaim,arena:(u64,u64),transfer:u64) -> Option<(Option<Self>,&[u8])> {
        if !bytes.starts_with(&SAMPLING_TAG.to_le_bytes()) {return Some((None,bytes));}
        let id=SamplingIdentity::from_wire(bytes)?;
        if id.reserved!=0 || id.generation==0 || (id.high,id.low)!=arena || id.transfer!=transfer ||
            (id.source_high,id.source_low)!=claim.allocation || id.layer!=claim.layer || id.slot!=claim.slot ||
            id.session!=claim.session || id.sequence!=claim.sequence || id.publication!=claim.publication {return None;}
        let sampling=Self::from_wire(bytes.get(std::mem::size_of::<SamplingIdentity>()..SAMPLING_ENVELOPE_BYTES)?)?;
        Some((Some(sampling.checked(width,height)?),bytes.get(SAMPLING_ENVELOPE_BYTES..)?))
    }
}
pub const LAYERS: u32 = 1;
pub const SLOTS: u32 = 2;

pub fn allocation_id(id: &str) -> Option<(u64, u64)> {
    if id.len() != 32 || !id.bytes().all(|byte| byte.is_ascii_hexdigit()) {
        return None;
    }
    let allocation = (
        u64::from_str_radix(&id[..16], 16).ok()?,
        u64::from_str_radix(&id[16..], 16).ok()?,
    );
    (allocation != (0, 0)).then_some(allocation)
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct TextureClaim {
    pub allocation: (u64, u64),
    pub layer: u32,
    pub slot: u32,
    pub session: u64,
    pub sequence: u64,
    pub publication: u64,
}

impl fmt::Display for TextureClaim {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            out,
            "{PREFIX}{:016x}{:016x}:{}:{}:{}:{}:{}",
            self.allocation.0,
            self.allocation.1,
            self.layer,
            self.slot,
            self.session,
            self.sequence,
            self.publication
        )
    }
}

impl FromStr for TextureClaim {
    type Err = ();

    fn from_str(label: &str) -> Result<Self, Self::Err> {
        let mut fields = label.strip_prefix(PREFIX).ok_or(())?.split(':');
        let allocation = allocation_id(fields.next().ok_or(())?).ok_or(())?;
        let mut number = || {
            let value = fields.next().ok_or(())?;
            if !value.bytes().all(|byte| byte.is_ascii_digit()) {
                return Err(());
            }
            value.parse::<u64>().map_err(|_| ())
        };
        let claim = Self {
            allocation,
            layer: number()?.try_into().map_err(|_| ())?,
            slot: number()?.try_into().map_err(|_| ())?,
            session: number()?,
            sequence: number()?,
            publication: number()?,
        };
        if fields.next().is_some()
            || claim.layer >= LAYERS
            || claim.slot >= SLOTS
            || (claim.session == 0 && claim.sequence == 0)
            || claim.publication == 0
        {
            return Err(());
        }
        Ok(claim)
    }
}

impl TextureClaim {
    // Native Drop closes new publications. A first create already issued
    // for a live read may finish while that exact physical slot is occupied.
    #[cfg(not(target_arch = "wasm32"))]
    pub fn admits_first(self, already_claimed: bool, closed: bool, occupant: Option<Self>) -> bool {
        !already_claimed && !closed && occupant == Some(self)
    }
}

// This state lives only in the occupied page slot. Its independent GPU
// settlement receipt never authorizes another page texture.
#[cfg(not(target_arch = "wasm32"))]
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub enum PageSlotClaim {
    #[default]
    Available,
    Imported,
    Released,
}

#[cfg(not(target_arch = "wasm32"))]
impl PageSlotClaim {
    pub fn reserve(
        &mut self,
        requested: TextureClaim,
        occupant: TextureClaim,
        destination_claimed: bool,
        closed: bool,
    ) -> bool {
        if !requested.admits_first(
            *self != Self::Available || destination_claimed,
            closed,
            Some(occupant),
        ) {
            return false;
        }
        *self = Self::Imported;
        true
    }

    pub fn release(&mut self) -> bool {
        std::mem::replace(self, Self::Released) != Self::Released
    }

    pub fn cancel_import(&mut self) {
        if *self == Self::Imported {
            *self = Self::Available;
        }
    }
}
