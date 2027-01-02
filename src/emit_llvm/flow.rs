//! Which guest registers can differ from the context at each synchronization point, and which of them matter later.
use super::Builder;
use super::context::{Boundary, Effects, SyncPoint};
use super::output::DirectEntries;
use std::collections::BTreeMap;

/// What an instruction does with the registers, in order. Masks are of context slots.
pub(super) enum Access {
    Read(u128),
    Write(u128),
    /// The index of a synchronization point.
    Event(usize),
    /// A path joins that skipped the synchronization points so far.
    Join,
}

/// One guest instruction.
pub(super) struct Step {
    pub(super) pc: u32,
    pub(super) accesses: Vec<Access>,
    /// The instructions of this function that can follow it.
    pub(super) next: Vec<u32>,
}

/// What is known just before a synchronization point.
#[derive(Clone, Copy)]
pub(super) struct Fact {
    /// The slots that can differ from the context.
    pub(super) dirty: u128,
    /// The slots that the interrupt reads, or that can be read before they are written. Only known for polls.
    pub(super) live: u128,
}

/// The stack pointer and the small data bases, r2 and r13. The runtime can call the program from an interrupt,
/// with these registers of the interrupted thread.
const INTERRUPT_READS: u128 = 1 << 1 | 1 << 2 | 1 << 13;

/// The slots of the FP lanes. Code can hold a lane as a single and never read its slot, so `live` does not know them.
const FP_SLOTS: u128 = (u64::MAX as u128) << 32;

/// What a save at this point makes readable, and what a reload after it finds changed.
fn effects(point: &SyncPoint, direct: &DirectEntries) -> Effects {
    match point.boundary {
        Boundary::Entry | Boundary::Poll { .. } => Effects::default(),
        Boundary::Helper(effects) => effects,
        Boundary::Direct(t) => direct.sigs.get(&t).map_or(Effects::ALL, |sig| sig.effects),
        Boundary::Return | Boundary::Full => Effects::ALL,
    }
}

impl Builder {
    /// The slots used in loops that call nothing, which are worth a host register.
    pub(super) fn loop_slots(&self) -> u128 {
        // A prefix sum, so that a function with many loops takes linear time to search for calls.
        let mut calls = Vec::with_capacity(self.steps.len() + 1);
        calls.push(0);
        for step in &self.steps {
            let here = step.accesses.iter().filter(|access| {
                matches!(access, Access::Event(e)
                    if matches!(self.events[*e].boundary, Boundary::Full | Boundary::Direct(_))
                        && self.events[*e].reload)
            });
            calls.push(calls.last().unwrap() + here.count());
        }
        let mut slots = 0;
        // Everything from here on was already counted for a loop that encloses it.
        let mut counted = self.steps.len();
        for (last, step) in self.steps.iter().enumerate().rev() {
            for &target in step.next.iter().filter(|&&target| target <= step.pc) {
                let first = self.steps.partition_point(|s| s.pc < target);
                if calls[last + 1] != calls[first] {
                    continue;
                }
                let end = counted.max(first).min(last + 1);
                for access in self.steps[first..end].iter().flat_map(|s| &s.accesses) {
                    if let Access::Read(mask) | Access::Write(mask) = access {
                        slots |= mask;
                    }
                }
                counted = counted.min(first);
            }
        }
        slots
    }

    /// The facts at each synchronization point. `arguments` are the slots that the caller passes in
    /// registers, past the context.
    pub(super) fn facts(&self, direct: &DirectEntries, entry: u32, arguments: u128) -> Vec<Fact> {
        let index: BTreeMap<u32, usize> = self
            .steps
            .iter()
            .enumerate()
            .map(|(n, step)| (step.pc, n))
            .collect();
        let next: Vec<Vec<usize>> = self
            .steps
            .iter()
            .map(|step| step.next.iter().map(|pc| index[pc]).collect())
            .collect();
        let live = self.live(direct, &next);
        let mut facts: Vec<Fact> = self
            .events
            .iter()
            .map(|point| Fact {
                dirty: 0,
                live: match point.boundary {
                    Boundary::Poll { target, lanes } => {
                        let registers = target
                            .and_then(|pc| index.get(&pc))
                            .map_or(!0, |&n| live[n]);
                        registers & !FP_SLOTS | u128::from(lanes) << 32 | INTERRUPT_READS
                    }
                    _ => !0,
                },
            })
            .collect();
        let Some(&first) = index.get(&entry) else {
            return facts; // A host function stands in for it.
        };
        let mut entering = vec![None; next.len()];
        entering[first] = Some(arguments);
        let mut work = vec![first];
        while let Some(n) = work.pop() {
            let dirty = self.dirty_after(n, entering[n].unwrap_or_default(), direct, &mut facts);
            for &target in &next[n] {
                let old = entering[target];
                if old.is_none_or(|old| dirty & !old != 0) {
                    entering[target] = Some(old.unwrap_or_default() | dirty);
                    work.push(target);
                }
            }
        }
        facts
    }

    /// The slots live before each step.
    fn live(&self, direct: &DirectEntries, next: &[Vec<usize>]) -> Vec<u128> {
        let mut before = vec![Vec::new(); next.len()];
        for (n, targets) in next.iter().enumerate() {
            for &target in targets {
                before[target].push(n);
            }
        }
        let mut live = vec![0; next.len()];
        let mut work: Vec<usize> = (0..next.len()).collect();
        while let Some(n) = work.pop() {
            let mut now = next[n].iter().fold(0, |mask, &target| mask | live[target]);
            for access in self.steps[n].accesses.iter().rev() {
                match *access {
                    Access::Read(mask) => now |= mask,
                    Access::Write(mask) => now &= !mask,
                    Access::Event(e) if !self.events[e].reload => {
                        now |= effects(&self.events[e], direct).inputs;
                    }
                    Access::Event(_) | Access::Join => {}
                }
            }
            if now != live[n] {
                live[n] = now;
                work.extend(&before[n]);
            }
        }
        live
    }

    /// Follows the dirty slots through step `n` and records them at its synchronization points.
    fn dirty_after(
        &self,
        n: usize,
        entering: u128,
        direct: &DirectEntries,
        facts: &mut [Fact],
    ) -> u128 {
        let accesses = &self.steps[n].accesses;
        // `around` is for a path that skips every synchronization point.
        let (mut dirty, mut around) = (entering, entering);
        for access in accesses {
            match *access {
                Access::Read(_) => {}
                Access::Write(mask) => {
                    dirty |= mask;
                    around |= mask;
                }
                Access::Join => dirty |= around,
                Access::Event(e) => {
                    facts[e].dirty |= dirty;
                    let point = &self.events[e];
                    let effects = effects(point, direct);
                    let sig = match point.boundary {
                        Boundary::Direct(t) => direct.sigs.get(&t),
                        _ => None,
                    };
                    // Arguments and results travel in registers, past the context.
                    if point.reload {
                        dirty = dirty & !effects.clobbers | sig.map_or(0, |sig| sig.out_mask);
                    } else {
                        dirty &= !effects.inputs | sig.map_or(0, |sig| sig.in_mask);
                    }
                }
            }
        }
        // A path can also leave the instruction before it reaches the last of them.
        if accesses.iter().any(|a| matches!(a, Access::Join)) {
            dirty |= around;
        }
        dirty
    }
}
