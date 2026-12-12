//! GCC's PowerPC exception tables. The guest unwinder chooses the handler and
//! restores the registers. The host needs the calls it may unwind past.

use crate::ppc::{self, Flow};
use crate::rpx::Section;
use std::collections::HashMap;

fn word(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(*data.get(at..)?.first_chunk()?))
}

fn uleb(data: &mut &[u8]) -> Option<u32> {
    let mut value = 0;
    for shift in (0..=28).step_by(7) {
        let byte = data.split_off_first()?;
        if shift == 28 && *byte > 15 {
            return None;
        }
        value |= u32::from(byte & 127) << shift;
        if byte & 128 == 0 {
            return Some(value);
        }
    }
    None
}

// Version 1 zPLR with absolute personality and LSDA, PC-relative sdata4 code.
fn supports_cie(data: &[u8]) -> Option<()> {
    let record = data.get(4..)?.get(..word(data, 0)? as usize)?;
    let mut fields = record.strip_prefix(b"\0\0\0\0\x01zPLR\0")?;
    uleb(&mut fields)?; // code alignment
    uleb(&mut fields)?; // skip signed data alignment
    fields.split_off_first()?; // return address register
    let size = uleb(&mut fields)? as usize;
    matches!(fields.get(..size)?, [0, _, _, _, _, 0, 0x1b]).then_some(())
}

fn call_sites(
    mut data: &[u8],
    start: u32,
    code: &[u8],
    pads: &mut HashMap<u32, u32>,
) -> Option<()> {
    // Omitted LPStart means offsets from the start of the function.
    if *data.split_off_first()? != 0xff {
        return None;
    }
    if *data.split_off_first()? != 0xff {
        uleb(&mut data)?;
    }
    if *data.split_off_first()? != 1 {
        return None;
    }
    let size = uleb(&mut data)? as usize;
    let mut sites = data.get(..size)?;
    while !sites.is_empty() {
        let offset = uleb(&mut sites)? as usize;
        let length = uleb(&mut sites)? as usize;
        let pad = uleb(&mut sites)?;
        uleb(&mut sites)?; // action
        if pad == 0 || pad & 3 != 0 || pad as usize >= code.len() || offset & 3 != 0 {
            continue;
        }
        let range = code.get(offset..offset.checked_add(length)?)?;
        for (n, bytes) in range.as_chunks::<4>().0.iter().enumerate() {
            let addr = start.checked_add((offset + n * 4) as u32)?;
            let flow = ppc::flow(u32::from_be_bytes(*bytes), addr);
            if matches!(flow, Flow::Call(_) | Flow::CondCall(_) | Flow::IndirectCall) {
                pads.insert(addr, start.checked_add(pad)?);
            }
        }
    }
    Some(())
}

pub fn landing_pads(sections: &[Section]) -> HashMap<u32, u32> {
    let mut pads = HashMap::new();
    for section in sections.iter().filter(|s| s.name == ".eh_frame") {
        let data = &section.data;
        let mut at = 0;
        while let Some(size) = word(data, at) {
            let end = at + 4 + size as usize;
            if size < 4 || end > data.len() {
                break;
            }
            let record = &data[at + 4..end];
            let back = word(record, 0).unwrap() as usize;
            let cie = (at + 4).checked_sub(back).and_then(|i| data.get(i..at));
            let pc = section.addr.wrapping_add(at as u32 + 8);
            at = end;
            if cie.and_then(supports_cie).is_none()
                || record.get(12) != Some(&4)
                || record.len() < 17
            {
                continue;
            }
            let start = pc.wrapping_add(word(record, 4).unwrap());
            let length = word(record, 8).unwrap() as usize;
            let lsda = word(record, 13).unwrap();
            let Some(text) = sections.iter().find(|s| s.is_code() && s.contains(start)) else {
                continue;
            };
            let Some(ro) = sections.iter().find(|s| s.is_loaded() && s.contains(lsda)) else {
                continue;
            };
            if let Some(code) = text
                .data
                .get((start - text.addr) as usize..)
                .and_then(|d| d.get(..length))
                && let Some(table) = ro.data.get((lsda - ro.addr) as usize..)
            {
                call_sites(table, start, code, &mut pads);
            }
        }
    }
    pads
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_calls_in_protected_ranges_get_a_landing_pad() {
        let code = [
            0x4800_0011u32,
            0x6000_0000,
            0x4E80_0421,
            0x4800_0011,
            0x4E80_0020,
        ]
        .map(u32::to_be_bytes)
        .concat();
        let table = [0xff, 0xff, 1, 8, 0, 12, 16, 1, 12, 4, 0, 0];
        let mut pads = HashMap::new();
        assert!(call_sites(&table[..11], 0x1000, &code, &mut pads).is_none());
        assert!(pads.is_empty());
        call_sites(&table, 0x1000, &code, &mut pads).unwrap();
        assert_eq!(pads, HashMap::from([(0x1000, 0x1010), (0x1008, 0x1010)]));
    }
}
