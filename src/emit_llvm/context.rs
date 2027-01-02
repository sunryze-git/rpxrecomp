//! The parts of the guest's context that lowering keeps in values, and what code reads and writes of them.

use std::collections::BTreeMap;

// Only slots cached by the emitter participate. FPSCR, GQR and reservation
// state are always accessed through the context.
pub(super) fn slot(off: u32) -> u128 {
    1 << match off {
        0..128 => off / 4,
        128..640 => 32 + (off - 128) / 8,
        640 | 644 => 96 + (off - 640) / 4,
        700..=711 => 98 + off - 700,
        _ => unreachable!("uncached context offset {off}"),
    }
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct Effects {
    pub(super) inputs: u128,
    pub(super) clobbers: u128,
}
impl Effects {
    pub(super) const ALL: Self = Self {
        inputs: !0,
        clobbers: !0,
    };
    pub(super) fn transfer(mask: u128, store: bool) -> Self {
        if store {
            Self {
                inputs: mask,
                clobbers: 0,
            }
        } else {
            Self {
                inputs: 0,
                clobbers: mask,
            }
        }
    }
}

#[derive(Clone, Copy)]
pub(super) enum Boundary {
    Entry,
    Return,
    Full,
    /// The cold path of an interrupt test, which leaves every register as it was.
    Poll {
        /// Where the function goes on, unless it leaves.
        target: Option<u32>,
        /// The FP lanes whose value still matters there.
        lanes: u64,
    },
    Helper(Effects),
    Direct(u32),
}

/// A double as the single that arithmetic takes.
#[derive(Clone)]
pub(super) struct Narrow {
    pub(super) value: String,
    /// Whether the arithmetic has to take the double instead, unless that is known not to be.
    pub(super) special: Option<String>,
}

pub(super) struct SyncPoint {
    pub(super) at: usize,
    pub(super) reload: bool,
    pub(super) boundary: Boundary,
    /// The FP lanes that have locals with their singles after an entry or a direct call. Before a direct call, those
    /// that are known then. Before a return, the results that are singles.
    pub(super) singles: BTreeMap<u32, Option<Narrow>>,
}

/// The FP registers that travel in direct calls, by their first lanes.
pub(super) const FP_ARGUMENTS: [u32; 4] = [136, 144, 152, 160];
pub(super) const FP_RESULTS: [u32; 2] = [136, 144];

// A read of a context slot, with what every writer guarantees about the byte.
pub(super) fn load(off: u32, ptr: char) -> String {
    let range = match off {
        700..=707 => ", !range !2",
        708..=710 => ", !range !1",
        _ => "",
    };
    format!("load {}, ptr %{ptr}{off}{range}", ty(off))
}
pub(super) fn ty(off: u32) -> &'static str {
    match off {
        128..640 => "double",
        700..=711 => "i8",
        _ => "i32",
    }
}
