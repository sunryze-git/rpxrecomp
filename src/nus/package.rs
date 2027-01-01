//! A title on Nintendo's update server: signed metadata (TMD), a ticket with the encrypted title key, and
//! encrypted contents, whose first one lists the files (FST).

use super::aes;
use crate::nand::signature;
use crate::{sha1, sha256};
use std::io::{Read, Write};
use std::path::{Component, Path, PathBuf};

const TITLE_ID: usize = 0x18C;
const TITLE_VERSION: usize = 0x1DC;
const CONTENT_COUNT: usize = 0x1DE;
const GROUPS_HASH: usize = 0x1E4;
const GROUPS: usize = 0x204;
const GROUP_SIZE: usize = 0x24;
const CONTENTS: usize = 0xB04;
const CONTENT_SIZE: usize = 0x30;

const TICKET_KEY: usize = 0x1BF;
const TICKET_TITLE_ID: usize = 0x1DC;
const TICKET_COMMON_KEY: usize = 0x1F1;

const ENCRYPTED: u16 = 1;
const HASHED: u16 = 2;
/// A hashed content consists of blocks with their hashes in front.
const BLOCK: usize = 0x10000;
const HASHES: usize = 0x400;
/// Each table in the hashes has 16 of them, for as many blocks or tables below.
const TABLE: usize = 16 * 20;

fn be16(data: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_be_bytes(data.get(at..at + 2)?.try_into().ok()?))
}

fn be32(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

fn be64(data: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_be_bytes(data.get(at..at + 8)?.try_into().ok()?))
}

#[derive(Clone, Debug, PartialEq)]
pub struct Content {
    pub id: u32,
    pub index: u16,
    pub kind: u16,
    pub size: u64,
    hash: [u8; 20],
}

#[derive(Debug)]
pub struct Metadata {
    pub version: u16,
    pub contents: Vec<Content>,
}

impl Metadata {
    /// Reads the metadata of `title`, which has to be signed by the key with the hash `signer`.
    pub fn parse(tmd: &[u8], title: u64, signer: &[u8; 32]) -> Result<Metadata, String> {
        let cut = "the title's metadata is cut off";
        let count = usize::from(be16(tmd, CONTENT_COUNT).ok_or(cut)?);
        let end = CONTENTS + count * CONTENT_SIZE;
        let records = tmd.get(CONTENTS..end).ok_or(cut)?;
        // The signature covers the hash of the groups, and these have the hashes of the contents.
        if !signature::signed_by(&tmd[..GROUPS], &tmd[end..], signer)
            || sha256::digest(&tmd[GROUPS..CONTENTS]) != tmd[GROUPS_HASH..GROUPS]
        {
            return Err("the title's metadata does not have Nintendo's signature".into());
        }
        let mut covered = 0;
        for group in tmd[GROUPS..CONTENTS].as_chunks::<GROUP_SIZE>().0 {
            let first = usize::from(be16(group, 0).ok_or(cut)?);
            let members = usize::from(be16(group, 2).ok_or(cut)?);
            if members == 0 {
                continue;
            }
            let range = first * CONTENT_SIZE..(first + members) * CONTENT_SIZE;
            if first != covered
                || records
                    .get(range)
                    .map(sha256::digest)
                    .as_ref()
                    .map(|h| &h[..])
                    != Some(&group[4..])
            {
                return Err("the title's list of contents is damaged".into());
            }
            covered += members;
        }
        if covered != count {
            return Err("the title's list of contents is damaged".into());
        }
        if be64(tmd, TITLE_ID) != Some(title) {
            return Err("the server sent the metadata of another title".into());
        }
        let contents = records
            .as_chunks::<CONTENT_SIZE>()
            .0
            .iter()
            .map(|record| {
                Some(Content {
                    id: be32(record, 0)?,
                    index: be16(record, 4)?,
                    kind: be16(record, 6)?,
                    size: be64(record, 8)?,
                    hash: record[16..36].try_into().ok()?,
                })
            })
            .collect::<Option<_>>()
            .ok_or(cut)?;
        Ok(Metadata {
            version: be16(tmd, TITLE_VERSION).ok_or(cut)?,
            contents,
        })
    }

    /// The bytes to download.
    pub fn size(&self) -> u64 {
        self.contents.iter().map(Content::encrypted_size).sum()
    }

    pub fn content(&self, index: u16) -> Result<&Content, String> {
        self.contents
            .iter()
            .find(|content| content.index == index)
            .ok_or_else(|| format!("the title has no content {index}"))
    }
}

/// The key of the title's contents, decrypted with the console's common key.
pub fn title_key(ticket: &[u8], title: u64, common: &[u8; 16]) -> Result<aes::Key, String> {
    let cut = "the title's ticket is cut off";
    if be64(ticket, TICKET_TITLE_ID).ok_or(cut)? != title {
        return Err("the server sent the ticket of another title".into());
    }
    if ticket.get(TICKET_COMMON_KEY) != Some(&0) {
        return Err("the title's ticket needs another common key".into());
    }
    let mut key: [u8; 16] = ticket[TICKET_KEY..TICKET_KEY + 16].try_into().unwrap();
    let mut iv = [0; 16];
    iv[..8].copy_from_slice(&title.to_be_bytes());
    aes::Key::new(common).decrypt(&mut key, &mut iv);
    Ok(aes::Key::new(&key))
}

#[derive(Debug)]
pub enum Damage {
    /// The download ended early or failed.
    Io(std::io::Error),
    /// It arrived but is not what the metadata promises.
    Hash,
    /// Trying again cannot help.
    Format(String),
}

impl From<std::io::Error> for Damage {
    fn from(error: std::io::Error) -> Self {
        Damage::Io(error)
    }
}

impl Content {
    pub fn is_hashed(&self) -> bool {
        self.kind & HASHED != 0
    }

    /// The size on the server.
    pub fn encrypted_size(&self) -> u64 {
        self.size.next_multiple_of(16)
    }

    /// Decrypts the content and writes its files' data. `tree` holds the top hashes of a hashed content.
    /// Everything was checked only when this returns without an error.
    pub fn decrypt(
        &self,
        key: &aes::Key,
        tree: &[u8],
        from: &mut impl Read,
        to: &mut impl Write,
    ) -> Result<(), Damage> {
        if self.kind & ENCRYPTED == 0 {
            return Err(Damage::Format(format!(
                "content {:08x} has the unknown type {:#x}",
                self.id, self.kind
            )));
        }
        if self.is_hashed() {
            return self.decrypt_blocks(key, tree, from, to);
        }
        let mut iv = [0; 16];
        iv[..2].copy_from_slice(&self.index.to_be_bytes());
        let mut state = sha1::Sha1::new();
        let mut buffer = vec![0; 1 << 18];
        let mut left = self.size;
        while left > 0 {
            let size = left.min(buffer.len() as u64) as usize;
            let encrypted = &mut buffer[..size.next_multiple_of(16)];
            from.read_exact(encrypted)?;
            key.decrypt(encrypted, &mut iv);
            state.update(&buffer[..size]);
            to.write_all(&buffer[..size])?;
            left -= size as u64;
        }
        if state.finish() == self.hash {
            Ok(())
        } else {
            Err(Damage::Hash)
        }
    }

    fn decrypt_blocks(
        &self,
        key: &aes::Key,
        tree: &[u8],
        from: &mut impl Read,
        to: &mut impl Write,
    ) -> Result<(), Damage> {
        if sha1::digest(tree) != self.hash {
            return Err(Damage::Hash);
        }
        if !self.size.is_multiple_of(BLOCK as u64) {
            return Err(Damage::Format(format!(
                "content {:08x} has the wrong size",
                self.id
            )));
        }
        let mut block = vec![0; BLOCK];
        for number in 0..self.size as usize / BLOCK {
            from.read_exact(&mut block)?;
            let (hashes, data) = block.split_at_mut(HASHES);
            key.decrypt(hashes, &mut [0; 16]);
            let entry = |table: &[u8], index: usize| -> Option<[u8; 20]> {
                table.get(index * 20..index * 20 + 20)?.try_into().ok()
            };
            let [data_hashes, tables, upper] =
                [0, 1, 2].map(|n| &hashes[n * TABLE..(n + 1) * TABLE]);
            let hash = entry(data_hashes, number % 16);
            if entry(tables, number / 16 % 16) != Some(sha1::digest(data_hashes))
                || entry(upper, number / 256 % 16) != Some(sha1::digest(tables))
                || entry(tree, number / 4096) != Some(sha1::digest(upper))
            {
                return Err(Damage::Hash);
            }
            let hash = hash.ok_or(Damage::Hash)?;
            key.decrypt(data, &mut hash[..16].try_into().unwrap());
            if sha1::digest(data) != hash {
                return Err(Damage::Hash);
            }
            to.write_all(data)?;
        }
        Ok(())
    }
}

#[derive(Debug, PartialEq)]
pub struct Entry {
    pub path: PathBuf,
    /// The index of the content that holds it.
    pub content: u16,
    pub offset: u64,
    pub size: u64,
}

/// What a title's first content lists, without the files that an update leaves in the game.
#[derive(Debug, Default)]
pub struct Listing {
    /// Also those without files here, as on the console. They can be mount points.
    pub directories: Vec<PathBuf>,
    pub files: Vec<Entry>,
}

pub fn listing(fst: &[u8]) -> Result<Listing, String> {
    parse_listing(fst).ok_or_else(|| "the title's list of files is damaged".into())
}

fn parse_listing(fst: &[u8]) -> Option<Listing> {
    const HEADER: usize = 0x20;
    const ENTRY: usize = 0x10;
    const DIRECTORY: u8 = 1;
    const ELSEWHERE: u8 = 0x80;
    const OFFSET_IN_BYTES: u16 = 4;

    if fst.get(..4)? != b"FST\0" {
        return None;
    }
    let factor = u64::from(be32(fst, 4)?);
    let table = fst.get(HEADER + be32(fst, 8)? as usize * HEADER..)?;
    let count = be32(table, 8)? as usize;
    let names = table.get(count.checked_mul(ENTRY)?..)?;
    let mut listing = Listing::default();
    // The directories around an entry, each with the number of the first entry after it.
    let mut around: Vec<(usize, &str)> = Vec::new();
    for number in 1..count {
        while around.last().is_some_and(|&(end, _)| end <= number) {
            around.pop();
        }
        let entry = &table[number * ENTRY..][..ENTRY];
        let name = names.get((be32(entry, 0)? & 0xFF_FFFF) as usize..)?;
        let name = std::str::from_utf8(name.split(|&b| b == 0).next()?).ok()?;
        let plain = matches!(
            Path::new(name).components().collect::<Vec<_>>()[..],
            [Component::Normal(part)] if part == name
        );
        if !plain {
            return None;
        }
        let path = around.iter().map(|&(_, name)| name).chain([name]).collect();
        let size = be32(entry, 8)?;
        if entry[0] & DIRECTORY != 0 {
            let end = around.last().map_or(count, |&(end, _)| end);
            if size as usize <= number || size as usize > end {
                return None;
            }
            around.push((size as usize, name));
            listing.directories.push(path);
        } else if entry[0] & ELSEWHERE == 0 {
            let offset = u64::from(be32(entry, 4)?);
            listing.files.push(Entry {
                path,
                content: be16(entry, 14)?,
                offset: if be16(entry, 12)? & OFFSET_IN_BYTES != 0 {
                    offset
                } else {
                    offset.checked_mul(factor)?
                },
                size: size.into(),
            });
        }
    }
    Some(listing)
}
