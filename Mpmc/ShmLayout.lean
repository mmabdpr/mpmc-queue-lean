/-
  Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
  SPDX-License-Identifier: CPAL-1.0
  The contents of this file are subject to the Common Public Attribution
  License Version 1.0 (the "License"); you may not use this file except in
  compliance with the License. You may obtain a copy of the License at
  https://opensource.org/license/cpal-1-0.
  The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
  Abdollahpour. See LICENSE and NOTICE.
-/
/-
  Layout arithmetic for the shared-memory channel.

  This module mirrors the constants and the offset formulas in
  `docs/design/shared-memory-design.md` section 5.  The C core computes the same
  quantities; the theorems below are the abstract arithmetic contract that
  the C implementation must satisfy (the C arithmetic itself is checked by
  tests and, when available, CBMC, not by this file).

  The mapping is laid out as

      [ header 4096 )
      [ data at 64 KiB, slots * align_up(slot_size, 128) )
      [ guard 2048 )
      [ data queue header + 128 * slots )
      [ guard 2048 )
      [ free queue header + 128 * slots )

  The queue header is the existing kernel header (`MPMC_HEADER_BYTES = 384`),
  so a queue extent is `384 + 128 * slots = 128 * (slots + 3)`.
-/

namespace Mpmc

namespace ShmLayout

/-! ## Alignment and constants -/

/-- Round `n` up to a multiple of `a`.  Only `a > 0` is used below. -/
def alignUp (n a : Nat) : Nat := (n + a - 1) / a * a

/-- Channel header bytes.  The ownership prefix lives at a fixed,
version-independent offset inside this prefix page. -/
def headerBytes : Nat := 4096

/-- Data starts at a 64 KiB boundary.  This is also 4 KiB and 16 KiB
aligned on page systems with those page sizes. -/
def dataAlign : Nat := 65536

/-- Slots and queue cells are 128-byte aligned. -/
def slotAlign : Nat := 128

/-- A 2 KiB granule guard separates data from the data queue and the data
queue from the free queue.  2 KiB is the architectural upper bound on the
ARM exclusive-reservation granule that the design guards against. -/
def guardBytes : Nat := 2048

/-- The existing kernel queue header (`MPMC_HEADER_BYTES`). -/
def queueHeaderBytes : Nat := 384

/-- Slot id bits in the packed descriptor. -/
def descSlotBits : Nat := 24

/-- The 24-bit descriptor slot mask. -/
def descSlotMask : Nat := 2 ^ descSlotBits - 1

/-- Maximum `slot_size`: 1 GiB. -/
def maxSlotSize : Nat := 2 ^ 30

/-- Maximum number of slots: `2^24`. -/
def maxSlots : Nat := 2 ^ 24

/-- The default configured mapping cap: 64 GiB. -/
def defaultCap : Nat := 2 ^ 36

/-- `alignUp n a` is a multiple of `a`. -/
theorem alignUp_mod (n a : Nat) (_ha : 0 < a) : alignUp n a % a = 0 := by
  unfold alignUp
  exact Nat.mul_mod_left _ _

/-- `alignUp` does not round below `n`. -/
theorem le_alignUp (n a : Nat) (ha : 0 < a) : n ≤ alignUp n a := by
  unfold alignUp
  have hlt : (n + a - 1) % a < a := Nat.mod_lt _ ha
  have hdecomp : n + a - 1 = (n + a - 1) / a * a + (n + a - 1) % a := by
    rw [Nat.mul_comm]
    exact (Nat.div_add_mod (n + a - 1) a).symm
  omega

/-- Rounding up overshoots by less than one alignment unit. -/
theorem alignUp_le_add (n a : Nat) (ha : 0 < a) : alignUp n a ≤ n + a - 1 := by
  unfold alignUp
  have hdecomp : n + a - 1 = (n + a - 1) / a * a + (n + a - 1) % a := by
    rw [Nat.mul_comm]
    exact (Nat.div_add_mod (n + a - 1) a).symm
  have hlt : (n + a - 1) % a < a := Nat.mod_lt _ ha
  omega

/-! ## Geometry -/

/-- The caller-visible geometry: number of slots and configured maximum
payload size. -/
structure Geometry where
  slots : Nat
  slotSize : Nat
  deriving Repr, DecidableEq

/-- Bytes between consecutive payload starts. -/
def slotStride (g : Geometry) : Nat := alignUp g.slotSize slotAlign

/-- Data start offset.  It is independent of the geometry. -/
def dataOff : Nat := alignUp headerBytes dataAlign

/-- Total bytes occupied by the slot payload array. -/
def dataBytes (g : Geometry) : Nat := g.slots * slotStride g

/-- Size of one kernel queue extent: its header plus one 128-byte slot per
channel slot. -/
def queueBytes (slots : Nat) : Nat := queueHeaderBytes + slots * slotAlign

/-- Data-queue offset. -/
def dataqOff (g : Geometry) : Nat := dataOff + dataBytes g + guardBytes

/-- Free-queue offset. -/
def freeqOff (g : Geometry) : Nat := dataqOff g + queueBytes g.slots + guardBytes

/-- Total mapping bytes. -/
def totalBytes (g : Geometry) : Nat := freeqOff g + queueBytes g.slots

/-- Start of payload slot `i`. -/
def payloadStart (g : Geometry) (i : Nat) : Nat := dataOff + i * slotStride g

/-- One-past-the-end of payload slot `i`.  The descriptor length may be
smaller; this is the maximal range the slot can touch. -/
def payloadEnd (g : Geometry) (i : Nat) : Nat := payloadStart g i + g.slotSize

/-! ## Validated geometry -/

/-- The validated geometry bounds from the design: power-of-two slots in
`[2, 2^24]` and `slot_size` in `[1, 2^30]`. -/
structure Valid (g : Geometry) : Prop where
  slots_ge : 2 ≤ g.slots
  slots_le : g.slots ≤ maxSlots
  slots_pow2 : ∃ k, 1 ≤ k ∧ k ≤ 24 ∧ g.slots = 2 ^ k
  slotSize_ge : 1 ≤ g.slotSize
  slotSize_le : g.slotSize ≤ maxSlotSize

/-- A mapping satisfies the configured cap when its total extent does not
exceed the cap. -/
def FitsCap (g : Geometry) (cap : Nat) : Prop := totalBytes g ≤ cap

/-! ## Basic arithmetic facts -/

theorem dataOff_eq : dataOff = 65536 := by
  decide

theorem slotStride_mod (g : Geometry) : slotStride g % slotAlign = 0 :=
  alignUp_mod _ _ (by decide)

theorem slotStride_ge_slotSize (g : Geometry) : g.slotSize ≤ slotStride g :=
  le_alignUp _ _ (by decide)

theorem slotStride_le (g : Geometry) : slotStride g ≤ g.slotSize + 127 := by
  unfold slotStride
  have h := alignUp_le_add g.slotSize slotAlign (by decide : 0 < slotAlign)
  simpa [slotAlign] using h

theorem slotStride_pos (g : Geometry) (h : 1 ≤ g.slotSize) : 0 < slotStride g := by
  have hle := slotStride_ge_slotSize g
  omega

theorem slotStride_ge_align (g : Geometry) (h : 1 ≤ g.slotSize) : slotAlign ≤ slotStride g := by
  have hq : 1 ≤ (g.slotSize + slotAlign - 1) / slotAlign := by
    rw [Nat.le_div_iff_mul_le (by decide : 0 < slotAlign)]
    omega
  have hmul : 1 * slotAlign ≤ (g.slotSize + slotAlign - 1) / slotAlign * slotAlign :=
    Nat.mul_le_mul_right slotAlign hq
  unfold slotStride alignUp
  omega

/-- Adding two multiples of `n` is a multiple of `n`. -/
theorem mod_add_zero (a b n : Nat) (ha : a % n = 0) (hb : b % n = 0) :
    (a + b) % n = 0 := by
  rw [Nat.add_mod, ha, hb]
  simp

/-- A multiple times anything is a multiple. -/
theorem mod_mul_zero_right (a b n : Nat) (hb : b % n = 0) : (a * b) % n = 0 := by
  rw [Nat.mul_mod, hb]
  simp

theorem queueBytes_mod (slots : Nat) : queueBytes slots % slotAlign = 0 := by
  unfold queueBytes queueHeaderBytes
  have h1 : 384 % slotAlign = 0 := by decide
  have h2 : (slots * slotAlign) % slotAlign = 0 := Nat.mul_mod_left _ _
  exact mod_add_zero 384 (slots * slotAlign) slotAlign h1 h2

theorem dataBytes_mod (g : Geometry) : dataBytes g % slotAlign = 0 := by
  unfold dataBytes
  exact mod_mul_zero_right _ _ _ (slotStride_mod g)

theorem dataOff_mod_64k : dataOff % dataAlign = 0 :=
  alignUp_mod _ _ (by decide)

theorem dataOff_mod_128 : dataOff % slotAlign = 0 := by
  rw [dataOff_eq]
  decide

theorem dataqOff_mod_128 (g : Geometry) : dataqOff g % slotAlign = 0 := by
  unfold dataqOff
  have h1 : (dataOff + dataBytes g) % slotAlign = 0 :=
    mod_add_zero _ _ _ dataOff_mod_128 (dataBytes_mod g)
  have h3 : guardBytes % slotAlign = 0 := by decide
  exact mod_add_zero _ _ _ h1 h3

theorem freeqOff_mod_128 (g : Geometry) : freeqOff g % slotAlign = 0 := by
  unfold freeqOff
  have h1 : (dataqOff g + queueBytes g.slots) % slotAlign = 0 :=
    mod_add_zero _ _ _ (dataqOff_mod_128 g) (queueBytes_mod g.slots)
  have h3 : guardBytes % slotAlign = 0 := by decide
  exact mod_add_zero _ _ _ h1 h3

theorem totalBytes_mod_128 (g : Geometry) : totalBytes g % slotAlign = 0 := by
  unfold totalBytes
  exact mod_add_zero _ _ _ (freeqOff_mod_128 g) (queueBytes_mod g.slots)

/-! ## No overflow -/

/-- Even at the largest accepted geometry the mapping fits in a signed
64-bit `off_t`; the 64 GiB default cap is a policy bound checked separately. -/
theorem totalBytes_lt_two_pow_63 (g : Geometry) (h : Valid g) :
    totalBytes g < 2 ^ 63 := by
  have hstride : slotStride g ≤ 2 ^ 30 + 127 := by
    have hle := slotStride_le g
    have hs : g.slotSize ≤ 2 ^ 30 := by simpa [maxSlotSize] using h.slotSize_le
    omega
  have hsl : g.slots ≤ 2 ^ 24 := by simpa [maxSlots] using h.slots_le
  have hdata : dataBytes g ≤ 2 ^ 24 * (2 ^ 30 + 127) := by
    unfold dataBytes
    exact Nat.mul_le_mul hsl hstride
  have hq : queueBytes g.slots ≤ 2 ^ 31 + 384 := by
    unfold queueBytes queueHeaderBytes slotAlign
    have hmul : g.slots * 128 ≤ 2 ^ 24 * 128 := Nat.mul_le_mul_right 128 hsl
    omega
  have htotal : totalBytes g ≤ 2 ^ 55 := by
    unfold totalBytes freeqOff dataqOff
    rw [dataOff_eq]
    have hg : guardBytes = 2048 := rfl
    rw [hg]
    have hq2 : 2 * queueBytes g.slots ≤ 2 * (2 ^ 31 + 384) :=
      Nat.mul_le_mul_left 2 hq
    omega
  exact Nat.lt_of_le_of_lt htotal (by decide)

/-- The two queue extents at maximum geometry are exactly 4 GiB. -/
theorem queueBytes_max : queueBytes maxSlots = 2 ^ 31 + 384 := by
  decide

theorem two_queues_at_max : 2 * queueBytes maxSlots = 2 ^ 32 + 768 := by
  decide

/-- A valid geometry can still exceed the default 64 GiB cap; the cap is a
real validation predicate, not a consequence of the per-field bounds. -/
theorem cap_can_reject_valid :
    ∃ g : Geometry, Valid g ∧ ¬ FitsCap g defaultCap := by
  refine ⟨⟨2 ^ 24, 2 ^ 20⟩, ?_, ?_⟩
  · refine
      { slots_ge := by decide
        slots_le := by decide
        slots_pow2 := ⟨24, by decide, by decide, rfl⟩
        slotSize_ge := by decide
        slotSize_le := by decide }
  · unfold FitsCap defaultCap totalBytes freeqOff dataqOff dataOff dataBytes queueBytes
      slotStride headerBytes dataAlign guardBytes queueHeaderBytes slotAlign
    decide

/-! ## Non-overlap -/

theorem header_le_data : headerBytes ≤ dataOff := by
  unfold dataOff
  have := le_alignUp headerBytes dataAlign (by decide)
  omega

theorem data_end_le_dataq (g : Geometry) : dataOff + dataBytes g ≤ dataqOff g := by
  unfold dataqOff
  omega

theorem dataq_end_le_freeq (g : Geometry) :
    dataqOff g + queueBytes g.slots ≤ freeqOff g := by
  unfold freeqOff
  omega

theorem freeq_end_eq_total (g : Geometry) : freeqOff g + queueBytes g.slots = totalBytes g := rfl

theorem payloadStart_ge_dataOff (g : Geometry) (i : Nat) : dataOff ≤ payloadStart g i := by
  unfold payloadStart
  omega

theorem payloadEnd_le_data_end (g : Geometry) {i : Nat} (hi : i < g.slots) :
    payloadEnd g i ≤ dataOff + dataBytes g := by
  have hstride := slotStride_ge_slotSize g
  have hstep : i * slotStride g + slotStride g = (i + 1) * slotStride g := by
    rw [Nat.succ_mul]
  have hmono : (i + 1) * slotStride g ≤ g.slots * slotStride g :=
    Nat.mul_le_mul_right _ (Nat.succ_le_of_lt hi)
  have hbytes : dataBytes g = g.slots * slotStride g := rfl
  unfold payloadEnd payloadStart
  omega

theorem payloadEnd_le_dataqOff (g : Geometry) {i : Nat} (hi : i < g.slots) :
    payloadEnd g i ≤ dataqOff g := by
  have h1 := payloadEnd_le_data_end g hi
  have h2 := data_end_le_dataq g
  omega

/-- Payload ranges of distinct slots are disjoint. -/
theorem payload_pairwise_disjoint (g : Geometry) {i j : Nat} (hij : i < j)
    (_hj : j < g.slots) :
    payloadEnd g i ≤ payloadStart g j := by
  have hstride := slotStride_ge_slotSize g
  have hmono : (i + 1) * slotStride g ≤ j * slotStride g :=
    Nat.mul_le_mul_right _ (Nat.succ_le_of_lt hij)
  have hstep : i * slotStride g + slotStride g = (i + 1) * slotStride g := by
    rw [Nat.succ_mul]
  unfold payloadEnd payloadStart
  omega

/-- Every payload slot ends before the data queue, so a conforming payload
write cannot share a 2 KiB guard granule with queue metadata. -/
theorem payload_before_queues (g : Geometry) {i : Nat} (hi : i < g.slots) :
    payloadEnd g i ≤ dataqOff g := payloadEnd_le_dataqOff g hi

theorem payload_within_mapping (g : Geometry) {i : Nat} (hi : i < g.slots) :
    dataOff ≤ payloadStart g i ∧ payloadEnd g i ≤ totalBytes g := by
  constructor
  · exact payloadStart_ge_dataOff g i
  · have h1 := payloadEnd_le_dataqOff g hi
    have h2 := data_end_le_dataq g
    have h3 := dataq_end_le_freeq g
    have h4 := freeq_end_eq_total g
    omega

/-- The slot start is 128-byte aligned. -/
theorem payloadStart_mod_128 (g : Geometry) (i : Nat) :
    payloadStart g i % slotAlign = 0 := by
  unfold payloadStart
  have h2 : (i * slotStride g) % slotAlign = 0 :=
    mod_mul_zero_right _ _ _ (slotStride_mod g)
  exact mod_add_zero _ _ _ dataOff_mod_128 h2

/-! ## Descriptor decoding -/

/-- Pack a descriptor as `len << 24 | slot`, expressed arithmetically.  This
is the same value as the C shift/or when the spare bits are zero. -/
def encodeDescriptor (len slot : Nat) : Nat := len * 2 ^ descSlotBits + slot

/-- Extract the 24-bit slot id. -/
def decodeSlot (d : Nat) : Nat := d % 2 ^ descSlotBits

/-- Extract the 40-bit length. -/
def decodeLen (d : Nat) : Nat := d / 2 ^ descSlotBits

theorem decodeSlot_encode (len slot : Nat) (h : slot < 2 ^ descSlotBits) :
    decodeSlot (encodeDescriptor len slot) = slot := by
  unfold decodeSlot encodeDescriptor
  rw [Nat.add_comm]
  rw [Nat.add_mul_mod_self_right]
  exact Nat.mod_eq_of_lt h

theorem decodeLen_encode (len slot : Nat) (h : slot < 2 ^ descSlotBits) :
    decodeLen (encodeDescriptor len slot) = len := by
  unfold decodeLen encodeDescriptor
  rw [Nat.add_comm]
  rw [Nat.mul_comm len (2 ^ descSlotBits)]
  rw [Nat.add_mul_div_left _ _ (by decide : 0 < 2 ^ descSlotBits)]
  rw [Nat.div_eq_of_lt h]
  omega

/-- A decoded descriptor is valid for `g` when its slot is in range and its
length fits the configured slot size. -/
def DescriptorValid (g : Geometry) (d : Nat) : Prop :=
  decodeSlot d < g.slots ∧ decodeLen d ≤ g.slotSize


/-- The direct form of the payload-containment contract: for a validated
geometry, an in-range slot id, and a payload length no larger than
`slot_size`, the whole payload range lies inside the mapping. -/
theorem payload_range_within_mapping (g : Geometry) (_h : Valid g)
    {slot len : Nat} (hslot : slot < g.slots) (hlen : len ≤ g.slotSize) :
    dataOff ≤ payloadStart g slot ∧
      payloadStart g slot + len ≤ totalBytes g := by
  have hrange := payload_within_mapping g hslot
  constructor
  · exact hrange.1
  · have he := hrange.2
    unfold payloadEnd at he
    omega

/-- The main layout contract: a validated geometry and a descriptor whose
slot is in range place the whole payload range inside the mapping. -/
theorem descriptor_payload_within (g : Geometry) (_h : Valid g) {d : Nat}
    (hd : DescriptorValid g d) :
    dataOff ≤ payloadStart g (decodeSlot d) ∧
      payloadEnd g (decodeSlot d) ≤ totalBytes g :=
  payload_within_mapping g hd.1

/-- The packed descriptor encoding round-trips for every in-range slot and
every length that fits the 40-bit field. -/
theorem descriptor_roundtrip (len slot : Nat) (hslot : slot < 2 ^ descSlotBits)
    (_hlen : len < 2 ^ 40) :
    decodeSlot (encodeDescriptor len slot) = slot ∧
      decodeLen (encodeDescriptor len slot) = len :=
  ⟨decodeSlot_encode len slot hslot, decodeLen_encode len slot hslot⟩

/-- A validated slot id and a descriptor length no larger than `slot_size`
stay inside the slot payload range. -/
theorem descriptor_length_within_slot (g : Geometry) {d : Nat}
    (hd : DescriptorValid g d) :
    payloadStart g (decodeSlot d) + decodeLen d ≤ payloadEnd g (decodeSlot d) := by
  have hl := hd.2
  unfold payloadEnd
  omega

/-! ## Bundled claims -/

/-- The complete arithmetic contract checked in this module. -/
structure LayoutOK (g : Geometry) : Prop where
  valid : Valid g
  total_off_t : totalBytes g < 2 ^ 63
  header_data : headerBytes ≤ dataOff
  data_dataq : dataOff + dataBytes g ≤ dataqOff g
  dataq_freeq : dataqOff g + queueBytes g.slots ≤ freeqOff g
  data_aligned : dataOff % dataAlign = 0
  stride_aligned : slotStride g % slotAlign = 0
  dataq_aligned : dataqOff g % slotAlign = 0
  freeq_aligned : freeqOff g % slotAlign = 0
  payloads_disjoint : ∀ i j, i < j → j < g.slots → payloadEnd g i ≤ payloadStart g j
  payload_in_mapping : ∀ i, i < g.slots → payloadEnd g i ≤ totalBytes g
  descriptor_in_mapping : ∀ d, DescriptorValid g d →
    payloadEnd g (decodeSlot d) ≤ totalBytes g

theorem layoutOK (g : Geometry) (h : Valid g) : LayoutOK g where
  valid := h
  total_off_t := totalBytes_lt_two_pow_63 g h
  header_data := header_le_data
  data_dataq := data_end_le_dataq g
  dataq_freeq := dataq_end_le_freeq g
  data_aligned := dataOff_mod_64k
  stride_aligned := slotStride_mod g
  dataq_aligned := dataqOff_mod_128 g
  freeq_aligned := freeqOff_mod_128 g
  payloads_disjoint := fun _ _ hij hj => payload_pairwise_disjoint g hij hj
  payload_in_mapping := fun _ hi => (payload_within_mapping g hi).2
  descriptor_in_mapping := fun _ hd => (payload_within_mapping g hd.1).2

end ShmLayout

end Mpmc
