//! Byte order of the cooked output. The game reads its data natively, with no swap at access (B-02), so the cook
//! writes in the target's order: little-endian for the PC builds (the default, the bytes they always had), big-endian
//! for the PS3 (`import --big-endian`). Every number the cook writes, or reads back from its own output, goes through
//! `Tgt`; readers of formats that are little-endian by specification (glTF, WAV) keep `from_le_bytes`.

use std::sync::atomic::{AtomicBool, Ordering};

static BIG: AtomicBool = AtomicBool::new(false);

/// Chooses the output's byte order. Set once, before the cook starts.
pub fn set_big_endian(big: bool) {
    BIG.store(big, Ordering::Relaxed);
}

/// Whether the cook writes big-endian.
pub fn big() -> bool {
    BIG.load(Ordering::Relaxed)
}

/// Numbers in the target's byte order, with the same shapes as `to_le_bytes` / `from_le_bytes`.
pub trait Tgt: Sized {
    type Bytes;
    fn to_tgt_bytes(self) -> Self::Bytes;
    fn from_tgt_bytes(bytes: Self::Bytes) -> Self;
}

macro_rules! impl_tgt {
    ($($t:ty => $n:expr),* $(,)?) => {$(
        impl Tgt for $t {
            type Bytes = [u8; $n];
            #[inline]
            fn to_tgt_bytes(self) -> [u8; $n] {
                if big() { self.to_be_bytes() } else { self.to_le_bytes() }
            }
            #[inline]
            fn from_tgt_bytes(bytes: [u8; $n]) -> Self {
                if big() { <$t>::from_be_bytes(bytes) } else { <$t>::from_le_bytes(bytes) }
            }
        }
    )*};
}

impl_tgt!(u8 => 1, i8 => 1, u16 => 2, i16 => 2, u32 => 4, i32 => 4, u64 => 8, i64 => 8, f32 => 4, f64 => 8,
          usize => std::mem::size_of::<usize>(), isize => std::mem::size_of::<isize>());

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn little_endian_is_the_default() {
        // The order is global and tests run in parallel: only the default is checked here.
        assert!(!big());
        assert_eq!(0x1122_3344u32.to_tgt_bytes(), [0x44, 0x33, 0x22, 0x11]);
        assert_eq!(u32::from_tgt_bytes([0x44, 0x33, 0x22, 0x11]), 0x1122_3344);
    }
}
