//! AES-128 decryption in CBC mode, as the console's titles and firmware use it.

const fn double(x: u8) -> u8 {
    (x << 1) ^ ((x >> 7) * 0x1B)
}

const fn times(mut a: u8, mut b: u8) -> u8 {
    let mut product = 0;
    while b != 0 {
        if b & 1 != 0 {
            product ^= a;
        }
        a = double(a);
        b >>= 1;
    }
    product
}

const SBOX: [u8; 256] = {
    let mut sbox = [0; 256];
    // p runs through all nonzero values and q through their inverses.
    let (mut p, mut q) = (1u8, 1u8);
    loop {
        p = times(p, 3);
        q = times(q, 0xF6);
        sbox[p as usize] =
            0x63 ^ q ^ q.rotate_left(1) ^ q.rotate_left(2) ^ q.rotate_left(3) ^ q.rotate_left(4);
        if p == 1 {
            break;
        }
    }
    sbox[0] = 0x63;
    sbox
};

const INVERSE: [u8; 256] = {
    let mut inverse = [0; 256];
    let mut i = 0;
    while i < 256 {
        inverse[SBOX[i] as usize] = i as u8;
        i += 1;
    }
    inverse
};

/// InvMixColumns of a column whose first byte is the index and whose others are zero.
const MIX: [u32; 256] = {
    let mut mix = [0; 256];
    let mut i = 0;
    while i < 256 {
        let x = i as u8;
        mix[i] = u32::from_be_bytes([times(x, 14), times(x, 9), times(x, 13), times(x, 11)]);
        i += 1;
    }
    mix
};

fn mix(column: [u8; 4]) -> u32 {
    MIX[column[0] as usize]
        ^ MIX[column[1] as usize].rotate_right(8)
        ^ MIX[column[2] as usize].rotate_right(16)
        ^ MIX[column[3] as usize].rotate_right(24)
}

pub struct Key {
    /// The round keys in the order of decryption.
    rounds: [[u32; 4]; 11],
}

impl Key {
    pub fn new(key: &[u8; 16]) -> Key {
        let mut rounds = expand(key);
        rounds.reverse();
        for column in rounds[1..10].iter_mut().flatten() {
            *column = mix(column.to_be_bytes());
        }
        Key { rounds }
    }

    fn block(&self, data: &[u8; 16]) -> u128 {
        let mut state: [u32; 4] = std::array::from_fn(|i| {
            u32::from_be_bytes(data[4 * i..4 * i + 4].try_into().unwrap()) ^ self.rounds[0][i]
        });
        // InvShiftRows takes each byte of a column from another column.
        let column = |state: &[u32; 4], i: usize| -> [u8; 4] {
            std::array::from_fn(|row| INVERSE[state[(i + 4 - row) % 4].to_be_bytes()[row] as usize])
        };
        for key in &self.rounds[1..10] {
            state = std::array::from_fn(|i| mix(column(&state, i)) ^ key[i]);
        }
        state = std::array::from_fn(|i| u32::from_be_bytes(column(&state, i)) ^ self.rounds[10][i]);
        state
            .iter()
            .fold(0, |all, &word| (all << 32) | u128::from(word))
    }

    /// Decrypts whole blocks in place and leaves in `iv` what the data after them needs.
    pub fn decrypt(&self, data: &mut [u8], iv: &mut [u8; 16]) {
        let (blocks, rest) = data.as_chunks_mut::<16>();
        assert!(rest.is_empty());
        for block in blocks {
            let encrypted = *block;
            *block = (self.block(&encrypted) ^ u128::from_be_bytes(*iv)).to_be_bytes();
            *iv = encrypted;
        }
    }
}

fn expand(key: &[u8; 16]) -> [[u32; 4]; 11] {
    let mut words = [0u32; 44];
    let mut constant = 1;
    for i in 0..44 {
        words[i] = if i < 4 {
            u32::from_be_bytes(key[4 * i..4 * i + 4].try_into().unwrap())
        } else {
            let mut last = words[i - 1];
            if i % 4 == 0 {
                let bytes = last.rotate_left(8).to_be_bytes();
                last = u32::from_be_bytes(bytes.map(|b| SBOX[b as usize]));
                last ^= u32::from(constant) << 24;
                constant = double(constant);
            }
            words[i - 4] ^ last
        };
    }
    std::array::from_fn(|round| std::array::from_fn(|i| words[4 * round + i]))
}

#[cfg(test)]
pub mod tests {
    use super::*;

    /// Encrypts whole blocks, for the tests that need encrypted titles.
    pub fn encrypt(key: &[u8; 16], data: &mut [u8], mut iv: [u8; 16]) {
        let rounds = expand(key).map(|round| {
            round
                .iter()
                .fold(0u128, |all, &word| (all << 32) | u128::from(word))
        });
        for block in data.as_chunks_mut::<16>().0 {
            let mut state =
                (u128::from_be_bytes(*block) ^ u128::from_be_bytes(iv) ^ rounds[0]).to_be_bytes();
            for (n, round) in rounds.iter().enumerate().skip(1) {
                let shifted: [u8; 16] =
                    std::array::from_fn(|i| SBOX[state[(i + 4 * (i % 4)) % 16] as usize]);
                state = shifted;
                if n < 10 {
                    for column in state.as_chunks_mut::<4>().0 {
                        let c = *column;
                        *column = std::array::from_fn(|i| {
                            double(c[i])
                                ^ times(c[(i + 1) % 4], 3)
                                ^ c[(i + 2) % 4]
                                ^ c[(i + 3) % 4]
                        });
                    }
                }
                state = (u128::from_be_bytes(state) ^ round).to_be_bytes();
            }
            *block = state;
            iv = state;
        }
    }

    #[test]
    fn fips_197_example() {
        let key = std::array::from_fn(|i| i as u8);
        let plain: [u8; 16] = std::array::from_fn(|i| i as u8 * 0x11);
        let encrypted = 0x69c4_e0d8_6a7b_0430_d8cd_b780_70b4_c55a_u128.to_be_bytes();
        let mut data = encrypted;
        Key::new(&key).decrypt(&mut data, &mut [0; 16]);
        assert_eq!(data, plain);
        encrypt(&key, &mut data, [0; 16]);
        assert_eq!(data, encrypted);
    }

    /// NIST SP 800-38A, F.2.2, in two calls.
    #[test]
    fn cbc_goes_on_from_the_last_block() {
        let key = 0x2b7e_1516_28ae_d2a6_abf7_1588_09cf_4f3c_u128.to_be_bytes();
        let mut iv = std::array::from_fn(|i| i as u8);
        let mut first = 0x7649_abac_8119_b246_cee9_8e9b_12e9_197d_u128.to_be_bytes();
        let mut second = 0x5086_cb9b_5072_19ee_95db_113a_9176_78b2_u128.to_be_bytes();
        let key = Key::new(&key);
        key.decrypt(&mut first, &mut iv);
        key.decrypt(&mut second, &mut iv);
        assert_eq!(
            u128::from_be_bytes(first),
            0x6bc1_bee2_2e40_9f96_e93d_7e11_7393_172a
        );
        assert_eq!(
            u128::from_be_bytes(second),
            0xae2d_8a57_1e03_ac9c_9eb7_6fac_45af_8e51
        );
    }
}
