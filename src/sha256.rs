use std::fs::File;
use std::io::{self, Read};
use std::num::NonZero;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::thread;

/// The most files read at once. Few, for the sake of drives that have to seek between them.
const THREADS: usize = 4;

const K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

/// Folds whole blocks into the hash.
type Compress = fn(&mut [u32; 8], &[[u8; 64]]);

struct State {
    compress: Compress,
    hash: [u32; 8],
    block: [u8; 64],
    filled: usize,
    length: u64,
}

impl State {
    fn new(compress: Compress) -> State {
        State {
            compress,
            hash: [
                0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
                0x5be0cd19,
            ],
            block: [0; 64],
            filled: 0,
            length: 0,
        }
    }

    fn update(&mut self, mut data: &[u8]) {
        self.length += data.len() as u64;
        if self.filled > 0 {
            let count = data.len().min(64 - self.filled);
            self.block[self.filled..self.filled + count].copy_from_slice(&data[..count]);
            self.filled += count;
            data = &data[count..];
            if self.filled < 64 {
                return;
            }
            (self.compress)(&mut self.hash, std::slice::from_ref(&self.block));
        }
        let (blocks, rest) = data.as_chunks::<64>();
        (self.compress)(&mut self.hash, blocks);
        self.block[..rest.len()].copy_from_slice(rest);
        self.filled = rest.len();
    }

    fn finish(mut self) -> [u32; 8] {
        let bits = self.length * 8;
        self.update(&[0x80]);
        while self.filled != 56 {
            self.update(&[0]);
        }
        self.update(&bits.to_be_bytes());
        self.hash
    }
}

fn portable(hash: &mut [u32; 8], blocks: &[[u8; 64]]) {
    for block in blocks {
        let mut w = [0u32; 64];
        for (i, word) in block.chunks_exact(4).enumerate() {
            w[i] = u32::from_be_bytes([word[0], word[1], word[2], word[3]]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = *hash;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let choose = (e & f) ^ (!e & g);
            let t1 = h
                .wrapping_add(s1)
                .wrapping_add(choose)
                .wrapping_add(K[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let majority = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(majority);
            (h, g, f, e, d, c, b, a) = (g, f, e, d.wrapping_add(t1), c, b, a, t1.wrapping_add(t2));
        }
        for (state, value) in hash.iter_mut().zip([a, b, c, d, e, f, g, h]) {
            *state = state.wrapping_add(value);
        }
    }
}

/// The CPU's SHA-256 instructions where it has them.
fn compressor() -> Compress {
    #[cfg(target_arch = "x86_64")]
    if is_x86_feature_detected!("sha") && is_x86_feature_detected!("sse4.1") {
        // SAFETY: the CPU has the features the function is compiled for.
        return |hash, blocks| unsafe { sha_ni(hash, blocks) };
    }
    #[cfg(all(target_arch = "aarch64", target_endian = "little"))]
    if std::arch::is_aarch64_feature_detected!("sha2") {
        // SAFETY: the CPU has the features the function is compiled for.
        return |hash, blocks| unsafe { armv8_sha2(hash, blocks) };
    }
    portable
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "sha,sse4.1")]
fn sha_ni(hash: &mut [u32; 8], blocks: &[[u8; 64]]) {
    use std::arch::x86_64::*;
    // SAFETY: each unaligned load and store covers 16 bytes of its array.
    unsafe {
        // The instructions keep the state as ABEF and CDGH.
        let dcba = _mm_loadu_si128(hash.as_ptr().cast());
        let hgfe = _mm_loadu_si128(hash.as_ptr().add(4).cast());
        let cdab = _mm_shuffle_epi32(dcba, 0xb1);
        let efgh = _mm_shuffle_epi32(hgfe, 0x1b);
        let mut abef = _mm_alignr_epi8(cdab, efgh, 8);
        let mut cdgh = _mm_blend_epi16(efgh, cdab, 0xf0);
        let big_endian = _mm_set_epi64x(0x0c0d0e0f08090a0b, 0x0405060700010203);
        for block in blocks {
            let before = (abef, cdgh);
            // The last 16 words of the message schedule, four to a register.
            let mut w: [__m128i; 4] = std::array::from_fn(|i| {
                let word = _mm_loadu_si128(block.as_ptr().add(16 * i).cast());
                _mm_shuffle_epi8(word, big_endian)
            });
            for i in 0..16 {
                if i >= 4 {
                    let partial = _mm_add_epi32(
                        _mm_sha256msg1_epu32(w[i % 4], w[(i + 1) % 4]),
                        _mm_alignr_epi8(w[(i + 3) % 4], w[(i + 2) % 4], 4),
                    );
                    w[i % 4] = _mm_sha256msg2_epu32(partial, w[(i + 3) % 4]);
                }
                let k = _mm_loadu_si128(K.as_ptr().add(4 * i).cast());
                let sum = _mm_add_epi32(w[i % 4], k);
                cdgh = _mm_sha256rnds2_epu32(cdgh, abef, sum);
                abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(sum, 0x0e));
            }
            abef = _mm_add_epi32(abef, before.0);
            cdgh = _mm_add_epi32(cdgh, before.1);
        }
        let feba = _mm_shuffle_epi32(abef, 0x1b);
        let dchg = _mm_shuffle_epi32(cdgh, 0xb1);
        _mm_storeu_si128(hash.as_mut_ptr().cast(), _mm_blend_epi16(feba, dchg, 0xf0));
        _mm_storeu_si128(
            hash.as_mut_ptr().add(4).cast(),
            _mm_alignr_epi8(dchg, feba, 8),
        );
    }
}

#[cfg(all(target_arch = "aarch64", target_endian = "little"))]
#[target_feature(enable = "sha2")]
fn armv8_sha2(hash: &mut [u32; 8], blocks: &[[u8; 64]]) {
    use std::arch::aarch64::*;
    // SAFETY: each load and store covers 16 bytes of its array.
    unsafe {
        let mut abcd = vld1q_u32(hash.as_ptr());
        let mut efgh = vld1q_u32(hash.as_ptr().add(4));
        for block in blocks {
            let before = (abcd, efgh);
            // The last 16 words of the message schedule, four to a register.
            let mut w: [uint32x4_t; 4] = std::array::from_fn(|i| {
                let bytes = vld1q_u8(block.as_ptr().add(16 * i));
                vreinterpretq_u32_u8(vrev32q_u8(bytes))
            });
            for i in 0..16 {
                if i >= 4 {
                    let partial = vsha256su0q_u32(w[i % 4], w[(i + 1) % 4]);
                    w[i % 4] = vsha256su1q_u32(partial, w[(i + 2) % 4], w[(i + 3) % 4]);
                }
                let sum = vaddq_u32(w[i % 4], vld1q_u32(K.as_ptr().add(4 * i)));
                let old = abcd;
                abcd = vsha256hq_u32(abcd, efgh, sum);
                efgh = vsha256h2q_u32(efgh, old, sum);
            }
            abcd = vaddq_u32(abcd, before.0);
            efgh = vaddq_u32(efgh, before.1);
        }
        vst1q_u32(hash.as_mut_ptr(), abcd);
        vst1q_u32(hash.as_mut_ptr().add(4), efgh);
    }
}

fn text(hash: [u32; 8]) -> String {
    hash.iter().map(|word| format!("{word:08x}")).collect()
}

pub fn digest(data: &[u8]) -> [u8; 32] {
    let mut state = State::new(compressor());
    state.update(data);
    let hash = state.finish();
    std::array::from_fn(|i| hash[i / 4].to_be_bytes()[i % 4])
}

pub fn bytes(data: &[u8]) -> String {
    let mut state = State::new(compressor());
    state.update(data);
    text(state.finish())
}

pub fn file(path: &Path) -> io::Result<String> {
    let mut file = File::open(path)?;
    let mut state = State::new(compressor());
    let mut buffer = vec![0; 1 << 16];
    loop {
        let count = file.read(&mut buffer)?;
        if count == 0 {
            return Ok(text(state.finish()));
        }
        state.update(&buffer[..count]);
    }
}

/// Hashes the files on a few threads. The results are in the order of `paths` and end with the
/// first error that `fatal` accepts, as if the files were read one after another.
pub fn files(paths: &[PathBuf], fatal: fn(&io::Error) -> bool) -> Vec<io::Result<String>> {
    let threads = thread::available_parallelism().map_or(1, NonZero::get);
    in_order(
        threads.min(THREADS),
        paths,
        |path| file(path),
        |result| result.as_ref().is_err_and(fatal),
    )
}

/// Runs `run` on the items on up to `threads` threads, up to the first result that `last` accepts.
/// Items are claimed in order, so all before that one have finished too.
fn in_order<T: Sync, R: Send>(
    threads: usize,
    items: &[T],
    run: impl Fn(&T) -> R + Sync,
    last: impl Fn(&R) -> bool + Sync,
) -> Vec<R> {
    let next = AtomicUsize::new(0);
    let stop = AtomicBool::new(false);
    let work = || {
        let mut done = Vec::new();
        while !stop.load(Ordering::Relaxed) {
            let index = next.fetch_add(1, Ordering::Relaxed);
            let Some(item) = items.get(index) else {
                break;
            };
            let result = run(item);
            if last(&result) {
                stop.store(true, Ordering::Relaxed);
            }
            done.push((index, result));
        }
        done
    };
    let mut done = thread::scope(|scope| {
        let others: Vec<_> = (1..threads.min(items.len()))
            // Without a thread to spare, the ones there are do the work.
            .map_while(|_| thread::Builder::new().spawn_scoped(scope, work).ok())
            .collect();
        let mut done = work();
        for other in others {
            done.extend(
                other
                    .join()
                    .unwrap_or_else(|e| std::panic::resume_unwind(e)),
            );
        }
        done
    });
    done.sort_unstable_by_key(|(index, _)| *index);
    if let Some(end) = done.iter().position(|(_, result)| last(result)) {
        done.truncate(end + 1);
    }
    done.into_iter().map(|(_, result)| result).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hash(compress: Compress, pieces: &[&[u8]]) -> String {
        let mut state = State::new(compress);
        for piece in pieces {
            state.update(piece);
        }
        text(state.finish())
    }

    #[test]
    fn both_paths_match_known_values() {
        let million = vec![b'a'; 1_000_000];
        for (data, expected) in [
            (
                &b""[..],
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            ),
            (
                b"abc",
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            ),
            (
                b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            ),
            (
                &million,
                "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
            ),
        ] {
            assert_eq!(hash(portable, &[data]), expected);
            assert_eq!(hash(compressor(), &[data]), expected);
        }
    }

    #[test]
    fn hardware_and_portable_paths_agree() {
        let data: Vec<u8> = (0..300u32).map(|i| (i * 197 + i / 7) as u8).collect();
        for length in 0..=data.len() {
            let data = &data[..length];
            let expected = hash(portable, &[data]);
            assert_eq!(hash(compressor(), &[data]), expected, "length {length}");
            for step in [1, 3, 7, 31, 63, 65, 127, 129] {
                let pieces: Vec<&[u8]> = data.chunks(step).collect();
                assert_eq!(hash(portable, &pieces), expected, "{length} by {step}");
                assert_eq!(hash(compressor(), &pieces), expected, "{length} by {step}");
            }
        }
        for first in 0..=129 {
            let pieces = [&data[..first], &[], &data[first..]];
            assert_eq!(hash(compressor(), &pieces), hash(portable, &[&data]));
        }
    }

    #[test]
    fn threads_keep_the_order_of_the_items() {
        let items: Vec<usize> = (0..1000).collect();
        for threads in [1, 2, 4, 9] {
            assert_eq!(
                in_order(threads, &items, |&i| i * 2, |_| false),
                items.iter().map(|i| i * 2).collect::<Vec<_>>()
            );
        }
        assert!(in_order(4, &items[..0], |&i| i, |_| false).is_empty());
    }

    #[test]
    fn the_first_error_is_reported_even_if_a_later_one_comes_first() {
        let items: Vec<usize> = (0..1000).collect();
        for threads in [1, 2, 4, 9] {
            let reached = AtomicUsize::new(0);
            let results = in_order(
                threads,
                &items,
                |&i| {
                    reached.fetch_max(i, Ordering::Relaxed);
                    if i == 100 {
                        thread::sleep(std::time::Duration::from_millis(20));
                    }
                    if i >= 100 { Err(i) } else { Ok(i) }
                },
                Result::is_err,
            );
            assert_eq!(results.len(), 101, "{threads} threads");
            assert_eq!(results[100], Err(100));
            // Work that had not started is left alone.
            assert!(reached.into_inner() < 100 + threads);
        }
    }

    #[test]
    fn files_end_at_the_first_fatal_error() {
        let dir = std::env::temp_dir().join(format!("rpxrecomp-sha256-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let paths: Vec<PathBuf> = (0..40).map(|i| dir.join(i.to_string())).collect();
        for (i, path) in paths.iter().enumerate() {
            match i {
                // Missing, which is not fatal below, and a directory, which cannot be read.
                5 => {}
                20 | 21 => std::fs::create_dir_all(path).unwrap(),
                _ => std::fs::write(path, path.as_os_str().as_encoded_bytes()).unwrap(),
            }
        }
        let results = files(&paths, |e| e.kind() != io::ErrorKind::NotFound);
        assert_eq!(results.len(), 21);
        for (i, (path, result)) in paths.iter().zip(&results).enumerate() {
            match (i, result) {
                (5, Err(e)) => assert_eq!(e.kind(), io::ErrorKind::NotFound),
                (20, Err(e)) => assert_eq!(e.kind(), io::ErrorKind::IsADirectory),
                (_, result) => assert_eq!(
                    result.as_ref().unwrap(),
                    &bytes(path.as_os_str().as_encoded_bytes())
                ),
            }
        }
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
