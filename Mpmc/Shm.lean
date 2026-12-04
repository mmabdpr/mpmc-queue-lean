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
  Abstract slot-ownership and FIFO model for the shared-memory channel.

  This is the protocol layer above the queue kernel.  A channel has `slots`
  fixed-size payload slots.  Each slot is in exactly one of five states:

      Free | Writing(owner) | Published | Reading(owner) | Leaked

  The free queue holds the Free ids, the data queue holds one packed
  descriptor per Published slot in publication order, and the client token
  tables hold the Writing/Reading owners.  The payload array is a heap: only
  the current owner of a Writing slot may supply the bytes, and a Published
  payload is never written again until its slot is recycled.

  A successful requeue appends a received message's descriptor to the
  data-queue tail as a new publication event, without copying or rewriting
  the payload.  FIFO is therefore by publication event: the same `(slot,
  len)` pair may recur across separate publications of one slot.

  The model is sequentially consistent.  It abstracts the two kernel
  instances to their effect at the successful cell compare-exchange, exactly
  as the kernel model's `EventStep` does.  It does not model weak memory,
  OS mapping, or the C implementation; those remain in the TCB.
-/

namespace Mpmc

namespace Shm

variable {Owner Payload : Type}

/-- Lifecycle of one slot. -/
inductive SlotState (Owner : Type) where
  | free
  | writing (owner : Owner)
  | published
  | reading (owner : Owner)
  | leaked
  deriving Repr

/-- One data-queue entry.  `len` is the validated descriptor length; the
published payload lives in the slot itself. -/
structure Descriptor (slots : Nat) where
  slot : Fin slots
  len : Nat
  deriving Repr, DecidableEq

/-- A live writable reservation. -/
structure Reservation (Owner : Type) (slots : Nat) where
  owner : Owner
  slot : Fin slots
  deriving Repr, DecidableEq

/-- A received message that still owns its slot until release. -/
structure Message (Owner : Type) (slots : Nat) where
  owner : Owner
  slot : Fin slots
  len : Nat
  deriving Repr, DecidableEq

/-- A client-visible token is either a reservation or a message.  A slot can
carry at most one of them, so `(kind, slot)` identifies a live ticket. -/
inductive TicketKind where
  | reservation
  | message
  deriving Repr, DecidableEq

/-- A live client token.  Its identity is its kind and slot; the owner is the
process that may consume it. -/
structure Ticket (Owner : Type) (slots : Nat) where
  kind : TicketKind
  owner : Owner
  slot : Fin slots
  deriving Repr, DecidableEq

/-- The abstract channel state.  Queue order matters only for `dataq`; the
free queue order is irrelevant.  The payload function is the abstract heap;
`none` means the slot holds no live value. -/
structure State (Owner Payload : Type) (slots : Nat) where
  status : Fin slots → SlotState Owner
  payload : Fin slots → Option Payload
  freeq : List (Fin slots)
  dataq : List (Descriptor slots)
  reservations : List (Reservation Owner slots)
  messages : List (Message Owner slots)
  /-- Number of successful data-queue pushes. -/
  dataPushed : Nat
  /-- Number of successful free-queue pushes. -/
  freePushed : Nat

/-! ## Ticket views -/

def reservationTicket (r : Reservation Owner slots) : Ticket Owner slots :=
  ⟨.reservation, r.owner, r.slot⟩

def messageTicket (m : Message Owner slots) : Ticket Owner slots :=
  ⟨.message, m.owner, m.slot⟩

/-- The live tickets of a state, derived from its reservation and message
tables.  There is no separate ticket store to fall out of sync. -/
def liveTickets (s : State Owner Payload slots) : List (Ticket Owner slots) :=
  s.reservations.map reservationTicket ++ s.messages.map messageTicket

theorem liveTickets_length (s : State Owner Payload slots) :
    (liveTickets s).length = s.reservations.length + s.messages.length := by
  simp [liveTickets, List.length_append]

theorem mem_liveTickets {s : State Owner Payload slots} {t : Ticket Owner slots} :
    t ∈ liveTickets s ↔
      (∃ r ∈ s.reservations, t = reservationTicket r) ∨
        (∃ m ∈ s.messages, t = messageTicket m) := by
  simp only [liveTickets, List.mem_append, List.mem_map]
  constructor
  · rintro (⟨r, hr, hrt⟩ | ⟨m, hm, hmt⟩)
    · exact Or.inl ⟨r, hr, hrt.symm⟩
    · exact Or.inr ⟨m, hm, hmt.symm⟩
  · rintro (⟨r, hr, hrt⟩ | ⟨m, hm, hmt⟩)
    · exact Or.inl ⟨r, hr, hrt.symm⟩
    · exact Or.inr ⟨m, hm, hmt.symm⟩

/-! ## The invariant -/

/-- Safety invariant for a channel state.

`dataLimit` and `freeLimit` are the per-queue publication horizons.  A
production channel uses `2^63 - capacity`; a test channel may use a tiny
horizon.  `dataPushed`/`freePushed` count successful pushes, so a queue is
exhausted for future pushes when its counter reaches its limit.

The five status sets are represented by the exact membership lists:
`freeq` is exactly the Free ids, `dataq` exactly the Published ids (in FIFO
order), `reservations` exactly the Writing ids, and `messages` exactly the
Reading ids.  Leaked ids are in none of them. -/
structure Inv (slotSize dataLimit freeLimit : Nat) (s : State Owner Payload slots) : Prop where
  /-- Free ids are duplicate-free and exactly the Free slots. -/
  freeq_nodup : s.freeq.Nodup
  freeq_status : ∀ i ∈ s.freeq, s.status i = .free
  free_complete : ∀ i, s.status i = .free → i ∈ s.freeq
  /-- Data-queue descriptors are duplicate-free and exactly the Published
  slots, with valid lengths. -/
  dataq_nodup : (s.dataq.map Descriptor.slot).Nodup
  dataq_status : ∀ d ∈ s.dataq, s.status d.slot = .published
  published_complete : ∀ i, s.status i = .published → ∃ d ∈ s.dataq, d.slot = i
  dataq_len : ∀ d ∈ s.dataq, d.len ≤ slotSize
  /-- Reservations are duplicate-free and exactly the Writing slots. -/
  res_nodup : (s.reservations.map Reservation.slot).Nodup
  res_status : ∀ r ∈ s.reservations, s.status r.slot = .writing r.owner
  writing_complete : ∀ i o, s.status i = .writing o → ∃ r ∈ s.reservations, r.slot = i ∧ r.owner = o
  /-- Messages are duplicate-free and exactly the Reading slots, with valid
  lengths. -/
  msg_nodup : (s.messages.map Message.slot).Nodup
  msg_status : ∀ m ∈ s.messages, s.status m.slot = .reading m.owner
  reading_complete : ∀ i o, s.status i = .reading o → ∃ m ∈ s.messages, m.slot = i ∧ m.owner = o
  msg_len : ∀ m ∈ s.messages, m.len ≤ slotSize
  /-- The payload heap: Free and Leaked slots hold no value; every live
  (Writing, Published, Reading) slot holds one. -/
  payload_free : ∀ i, s.status i = .free → s.payload i = none
  payload_leaked : ∀ i, s.status i = .leaked → s.payload i = none
  payload_live : ∀ i, s.status i ≠ .free → s.status i ≠ .leaked → ∃ v, s.payload i = some v
  /-- Horizon counters never pass their limits. -/
  dataPushed_le : s.dataPushed ≤ dataLimit
  freePushed_le : s.freePushed ≤ freeLimit

/-- Initial channel: every slot free, both queues empty, zero push counters.
The real initializer seeds the free queue with actual kernel pushes; the
abstract seed is this exact set of free ids. -/
def initial (slots : Nat) : State Owner Payload slots where
  status := fun _ => .free
  payload := fun _ => none
  freeq := List.finRange slots
  dataq := []
  reservations := []
  messages := []
  dataPushed := 0
  freePushed := 0

theorem initial_inv (slotSize dataLimit freeLimit slots : Nat) :
    Inv (Owner := Owner) (Payload := Payload) slotSize dataLimit freeLimit
      (initial (Owner := Owner) (Payload := Payload) slots)
    where
  freeq_nodup := List.nodup_finRange slots
  freeq_status := by
    intro i _; rfl
  free_complete := by
    intro i _
    exact List.mem_finRange i
  dataq_nodup := by simp [initial]
  dataq_status := by simp [initial]
  published_complete := by simp [initial]
  dataq_len := by simp [initial]
  res_nodup := by simp [initial]
  res_status := by simp [initial]
  writing_complete := by simp [initial]
  msg_nodup := by simp [initial]
  msg_status := by simp [initial]
  reading_complete := by simp [initial]
  msg_len := by simp [initial]
  payload_free := by
    intro i _; rfl
  payload_leaked := by
    intro i h; cases h
  payload_live := by
    intro i h _; exact absurd rfl h
  dataPushed_le := Nat.zero_le _
  freePushed_le := Nat.zero_le _

/-! ## Status tags and counts -/

/-- Numeric tag for the five slot states. -/
def statusTag : SlotState Owner → Nat
  | .free => 0
  | .writing _ => 1
  | .published => 2
  | .reading _ => 3
  | .leaked => 4

theorem statusTag_lt_five (st : SlotState Owner) : statusTag st < 5 := by
  cases st <;> simp [statusTag]

theorem statusTag_free_iff (st : SlotState Owner) : (statusTag st == 0) = true ↔ st = .free := by
  cases st <;> simp [statusTag]

theorem statusTag_writing_iff (st : SlotState Owner) :
    (statusTag st == 1) = true ↔ ∃ o, st = .writing o := by cases st <;> simp [statusTag]

theorem statusTag_published_iff (st : SlotState Owner) :
    (statusTag st == 2) = true ↔ st = .published := by cases st <;> simp [statusTag]

theorem statusTag_reading_iff (st : SlotState Owner) :
    (statusTag st == 3) = true ↔ ∃ o, st = .reading o := by cases st <;> simp [statusTag]

theorem statusTag_leaked_iff (st : SlotState Owner) :
    (statusTag st == 4) = true ↔ st = .leaked := by cases st <;> simp [statusTag]

/-- Splitting a list by a five-valued tag gives five lists whose lengths add
to the original length.  This is the combinatorial core of the
`F + R + D + M + L = slots` partition. -/
theorem five_filter_length {α : Type} (l : List α) (t : α → Nat) (h : ∀ a ∈ l, t a < 5) :
    (l.filter (fun a => t a == 0)).length + (l.filter (fun a => t a == 1)).length +
        (l.filter (fun a => t a == 2)).length +
        (l.filter (fun a => t a == 3)).length +
        (l.filter (fun a => t a == 4)).length =
      l.length := by
  induction l with
  | nil => simp
  | cons a as ih =>
    have ha : t a < 5 := h a (by simp)
    have has : ∀ x ∈ as, t x < 5 := fun x hx => h x (by simp [hx])
    have ihas := ih has
    have hcases : t a = 0 ∨ t a = 1 ∨ t a = 2 ∨ t a = 3 ∨ t a = 4 := by omega
    rcases hcases with h0 | h1 | h2 | h3 | h4
    · simp [h0]; omega
    · simp [h1]; omega
    · simp [h2]; omega
    · simp [h3]; omega
    · simp [h4]; omega

/-- Slots whose status is Free. -/
def freeSlots (s : State Owner Payload slots) : List (Fin slots) :=
  (List.finRange slots).filter (fun i => statusTag (s.status i) == 0)

/-- Slots whose status is Writing (any owner). -/
def writingSlots (s : State Owner Payload slots) : List (Fin slots) :=
  (List.finRange slots).filter (fun i => statusTag (s.status i) == 1)

/-- Slots whose status is Published. -/
def publishedSlots (s : State Owner Payload slots) : List (Fin slots) :=
  (List.finRange slots).filter (fun i => statusTag (s.status i) == 2)

/-- Slots whose status is Reading (any owner). -/
def readingSlots (s : State Owner Payload slots) : List (Fin slots) :=
  (List.finRange slots).filter (fun i => statusTag (s.status i) == 3)

/-- Slots whose status is Leaked. -/
def leakedSlots (s : State Owner Payload slots) : List (Fin slots) :=
  (List.finRange slots).filter (fun i => statusTag (s.status i) == 4)

theorem freeSlots_nodup (s : State Owner Payload slots) : (freeSlots s).Nodup :=
  List.Pairwise.filter _ (List.nodup_finRange slots)

theorem publishedSlots_nodup (s : State Owner Payload slots) : (publishedSlots s).Nodup :=
  List.Pairwise.filter _ (List.nodup_finRange slots)

theorem writingSlots_nodup (s : State Owner Payload slots) : (writingSlots s).Nodup :=
  List.Pairwise.filter _ (List.nodup_finRange slots)

theorem readingSlots_nodup (s : State Owner Payload slots) : (readingSlots s).Nodup :=
  List.Pairwise.filter _ (List.nodup_finRange slots)

theorem leakedSlots_nodup (s : State Owner Payload slots) : (leakedSlots s).Nodup :=
  List.Pairwise.filter _ (List.nodup_finRange slots)

/-- The free-queue length equals the number of Free slots. -/
theorem freeSlots_length {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) : (freeSlots s).length = s.freeq.length := by
  apply Nat.le_antisymm
  · apply List.Nodup.length_le_of_subset (freeSlots_nodup s)
    intro i hi
    simp only [freeSlots, List.mem_filter] at hi
    exact h.free_complete i ((statusTag_free_iff _).1 hi.2)
  · apply List.Nodup.length_le_of_subset h.freeq_nodup
    intro i hi
    simp only [freeSlots, List.mem_filter]
    exact ⟨List.mem_finRange i, (statusTag_free_iff _).2 (h.freeq_status i hi)⟩

/-- The data-queue length equals the number of Published slots. -/
theorem publishedSlots_length {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) : (publishedSlots s).length = s.dataq.length := by
  apply Nat.le_antisymm
  · have hle :=
      List.Nodup.length_le_of_subset (publishedSlots_nodup s) (l₂ := s.dataq.map Descriptor.slot)
        (by
          intro i hi
          simp only [publishedSlots, List.mem_filter] at hi
          obtain ⟨d, hd, hds⟩ := h.published_complete i ((statusTag_published_iff _).1 hi.2)
          rw [List.mem_map]
          exact ⟨d, hd, hds⟩)
    simpa using hle
  · have hle :=
      List.Nodup.length_le_of_subset h.dataq_nodup (l₂ := publishedSlots s)
        (by
          intro i hi
          obtain ⟨d, hd, rfl⟩ := List.mem_map.mp hi
          simp only [publishedSlots, List.mem_filter]
          exact ⟨List.mem_finRange d.slot, (statusTag_published_iff _).2 (h.dataq_status d hd)⟩)
    simpa using hle

/-- The reservation length equals the number of Writing slots. -/
theorem writingSlots_length {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) : (writingSlots s).length = s.reservations.length := by
  apply Nat.le_antisymm
  · have hle :=
      List.Nodup.length_le_of_subset (writingSlots_nodup s) (l₂ :=
        s.reservations.map Reservation.slot)
        (by
          intro i hi
          simp only [writingSlots, List.mem_filter] at hi
          obtain ⟨o, ho⟩ := (statusTag_writing_iff _).1 hi.2
          obtain ⟨r, hr, hrs, _⟩ := h.writing_complete i o ho
          rw [List.mem_map]
          exact ⟨r, hr, hrs⟩)
    simpa using hle
  · have hle :=
      List.Nodup.length_le_of_subset h.res_nodup (l₂ := writingSlots s)
        (by
          intro i hi
          obtain ⟨r, hr, rfl⟩ := List.mem_map.mp hi
          simp only [writingSlots, List.mem_filter]
          exact
            ⟨List.mem_finRange r.slot, (statusTag_writing_iff _).2 ⟨r.owner, h.res_status r hr⟩⟩)
    simpa using hle

/-- The message length equals the number of Reading slots. -/
theorem readingSlots_length {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) : (readingSlots s).length = s.messages.length := by
  apply Nat.le_antisymm
  · have hle :=
      List.Nodup.length_le_of_subset (readingSlots_nodup s) (l₂ := s.messages.map Message.slot)
        (by
          intro i hi
          simp only [readingSlots, List.mem_filter] at hi
          obtain ⟨o, ho⟩ := (statusTag_reading_iff _).1 hi.2
          obtain ⟨m, hm, hms, _⟩ := h.reading_complete i o ho
          rw [List.mem_map]
          exact ⟨m, hm, hms⟩)
    simpa using hle
  · have hle :=
      List.Nodup.length_le_of_subset h.msg_nodup (l₂ := readingSlots s)
        (by
          intro i hi
          obtain ⟨m, hm, rfl⟩ := List.mem_map.mp hi
          simp only [readingSlots, List.mem_filter]
          exact
            ⟨List.mem_finRange m.slot, (statusTag_reading_iff _).2 ⟨m.owner, h.msg_status m hm⟩⟩)
    simpa using hle

/-- The five status categories partition the slot universe. -/
theorem counts_partition {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    s.freeq.length + s.reservations.length + s.dataq.length + s.messages.length +
        (leakedSlots s).length =
      slots := by
  have hfive :=
    five_filter_length (List.finRange slots) (fun i => statusTag (s.status i))
      (fun i _ => statusTag_lt_five (s.status i))
  have hfive' :
    (freeSlots s).length + (writingSlots s).length + (publishedSlots s).length +
        (readingSlots s).length +
        (leakedSlots s).length =
      slots := by
    simpa [freeSlots, writingSlots, publishedSlots, readingSlots, leakedSlots] using hfive
  have hf := freeSlots_length h
  have hw := writingSlots_length h
  have hp := publishedSlots_length h
  have hr := readingSlots_length h
  omega

/-- A data queue with a live reservation has space for another descriptor. -/
theorem dataq_length_lt_slots_of_reservation {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {r : Reservation Owner slots} (hr : r ∈ s.reservations) : s.dataq.length < slots := by
  have hcount := counts_partition h
  have hres : 0 < s.reservations.length := List.length_pos_of_mem hr
  omega

/-- A free queue with a live reservation has space for a recycled id. -/
theorem freeq_length_lt_slots_of_reservation {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {r : Reservation Owner slots} (hr : r ∈ s.reservations) : s.freeq.length < slots := by
  have hcount := counts_partition h
  have hres : 0 < s.reservations.length := List.length_pos_of_mem hr
  omega

/-- A free queue with a live message has space for a recycled id. -/
theorem freeq_length_lt_slots_of_message {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {m : Message Owner slots} (hm : m ∈ s.messages) : s.freeq.length < slots := by
  have hcount := counts_partition h
  have hmsg : 0 < s.messages.length := List.length_pos_of_mem hm
  omega

/-- A data queue with a live message has space for another descriptor: the
Reading slot is not in the data queue. -/
theorem dataq_length_lt_slots_of_message {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {m : Message Owner slots} (hm : m ∈ s.messages) : s.dataq.length < slots := by
  have hcount := counts_partition h
  have hmsg : 0 < s.messages.length := List.length_pos_of_mem hm
  omega

/-! ## Duplicate-free ids and live tickets -/

/-- Two lists have no element in common. -/
def ListsDisjoint {α : Type} (l₁ l₂ : List α) : Prop :=
  ∀ x, x ∈ l₁ → x ∈ l₂ → False

theorem Inv.freeq_dataq_disjoint {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint s.freeq (s.dataq.map Descriptor.slot) := by
  intro i hf hd
  have h1 := h.freeq_status i hf
  obtain ⟨d, hdm, hds⟩ := List.mem_map.mp hd
  have h2 := h.dataq_status d hdm
  rw [hds] at h2
  rw [h1] at h2
  cases h2

theorem Inv.freeq_res_disjoint {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint s.freeq (s.reservations.map Reservation.slot) := by
  intro i hf hr
  have h1 := h.freeq_status i hf
  obtain ⟨r, hrm, hrs⟩ := List.mem_map.mp hr
  have h2 := h.res_status r hrm
  rw [hrs] at h2
  rw [h1] at h2
  cases h2

theorem Inv.freeq_msg_disjoint {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint s.freeq (s.messages.map Message.slot) := by
  intro i hf hm
  have h1 := h.freeq_status i hf
  obtain ⟨m, hmm, hms⟩ := List.mem_map.mp hm
  have h2 := h.msg_status m hmm
  rw [hms] at h2
  rw [h1] at h2
  cases h2

theorem Inv.dataq_res_disjoint {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint (s.dataq.map Descriptor.slot) (s.reservations.map Reservation.slot) := by
  intro i hd hr
  obtain ⟨d, hdm, hds⟩ := List.mem_map.mp hd
  obtain ⟨r, hrm, hrs⟩ := List.mem_map.mp hr
  have h1 := h.dataq_status d hdm
  have h2 := h.res_status r hrm
  rw [hds] at h1
  rw [hrs] at h2
  rw [h1] at h2
  cases h2

theorem Inv.dataq_msg_disjoint {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint (s.dataq.map Descriptor.slot) (s.messages.map Message.slot) := by
  intro i hd hm
  obtain ⟨d, hdm, hds⟩ := List.mem_map.mp hd
  obtain ⟨m, hmm, hms⟩ := List.mem_map.mp hm
  have h1 := h.dataq_status d hdm
  have h2 := h.msg_status m hmm
  rw [hds] at h1
  rw [hms] at h2
  rw [h1] at h2
  cases h2

theorem Inv.res_msg_disjoint {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    ListsDisjoint (s.reservations.map Reservation.slot) (s.messages.map Message.slot) := by
  intro i hr hm
  obtain ⟨r, hrm, hrs⟩ := List.mem_map.mp hr
  obtain ⟨m, hmm, hms⟩ := List.mem_map.mp hm
  have h1 := h.res_status r hrm
  have h2 := h.msg_status m hmm
  rw [hrs] at h1
  rw [hms] at h2
  rw [h1] at h2
  cases h2

/-- Every id appears in at most one of the four live id lists, and each list
is duplicate-free.  This is the duplicate-free-ids invariant. -/
theorem Inv.ids_duplicate_free {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) :
    s.freeq.Nodup ∧
      (s.dataq.map Descriptor.slot).Nodup ∧
      (s.reservations.map Reservation.slot).Nodup ∧
      (s.messages.map Message.slot).Nodup ∧
      ListsDisjoint s.freeq (s.dataq.map Descriptor.slot) ∧
      ListsDisjoint s.freeq (s.reservations.map Reservation.slot) ∧
      ListsDisjoint s.freeq (s.messages.map Message.slot) ∧
      ListsDisjoint (s.dataq.map Descriptor.slot) (s.reservations.map Reservation.slot) ∧
      ListsDisjoint (s.dataq.map Descriptor.slot) (s.messages.map Message.slot) ∧
      ListsDisjoint (s.reservations.map Reservation.slot) (s.messages.map Message.slot) :=
  ⟨h.freeq_nodup, h.dataq_nodup, h.res_nodup, h.msg_nodup, h.freeq_dataq_disjoint,
    h.freeq_res_disjoint, h.freeq_msg_disjoint, h.dataq_res_disjoint, h.dataq_msg_disjoint,
    h.res_msg_disjoint⟩

/-- Live ticket entries are duplicate-free. -/
theorem Inv.liveTickets_nodup {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) : (liveTickets s).Nodup := by
  rw [liveTickets, List.nodup_append]
  constructor
  · have hp :
      List.Pairwise (fun r1 r2 : Reservation Owner slots => r1.slot ≠ r2.slot) s.reservations := by
      have hres := h.res_nodup
      change
        List.Pairwise (fun a b : Fin slots => a ≠ b)
          (List.map Reservation.slot s.reservations) at hres
      rwa [List.pairwise_map] at hres
    exact
      hp.map reservationTicket
        (by
          intro r1 r2 hne heq
          exact hne (by simpa [reservationTicket] using congrArg Ticket.slot heq))
  · constructor
    · have hp :
        List.Pairwise (fun m1 m2 : Message Owner slots => m1.slot ≠ m2.slot) s.messages := by
        have hmsg := h.msg_nodup
        change
          List.Pairwise (fun a b : Fin slots => a ≠ b) (List.map Message.slot s.messages) at hmsg
        rwa [List.pairwise_map] at hmsg
      exact
        hp.map messageTicket
          (by
            intro m1 m2 hne heq
            exact hne (by simpa [messageTicket] using congrArg Ticket.slot heq))
    · intro a ha b hb heq
      obtain ⟨r, hr, rfl⟩ := List.mem_map.mp ha
      obtain ⟨m, hm, rfl⟩ := List.mem_map.mp hb
      have hslot : r.slot = m.slot := by
        simpa [reservationTicket, messageTicket] using congrArg Ticket.slot heq
      have h1 := h.res_status r hr
      have h2 := h.msg_status m hm
      rw [hslot] at h1
      rw [h1] at h2
      cases h2

/-! ## Crash leaking -/

variable [DecidableEq Owner]

/-- The status after a crash of `o`: only `o`'s Writing and Reading slots
become Leaked; every other slot keeps its status. -/
def leakStatus (o : Owner) : SlotState Owner → SlotState Owner
  | .writing o' => if o' = o then .leaked else .writing o'
  | .reading o' => if o' = o then .leaked else .reading o'
  | st => st

/-- The payload after a crash: a slot that becomes Leaked loses its value;
all other slots keep theirs. -/
def leakPayload (o : Owner) (st : SlotState Owner) (p : Option Payload) : Option Payload :=
  match leakStatus o st with
  | .leaked => none
  | _ => p

/-- Apply a crash of `o` to a state: mark all of its live reservations and
messages Leaked and drop their tickets.  Published messages, the free queue,
and all other owners are untouched. -/
def leakOwned (s : State Owner Payload slots) (o : Owner) : State Owner Payload slots where
  status := fun i => leakStatus o (s.status i)
  payload := fun i => leakPayload o (s.status i) (s.payload i)
  freeq := s.freeq
  dataq := s.dataq
  reservations := s.reservations.filter (fun r => r.owner ≠ o)
  messages := s.messages.filter (fun m => m.owner ≠ o)
  dataPushed := s.dataPushed
  freePushed := s.freePushed

theorem leakStatus_free (o : Owner) : leakStatus o .free = .free :=
  rfl

theorem leakStatus_published (o : Owner) : leakStatus o .published = .published :=
  rfl

theorem leakStatus_leaked (o : Owner) : leakStatus o .leaked = .leaked :=
  rfl

theorem leakStatus_writing_ne {o o' : Owner} (h : o' ≠ o) :
    leakStatus o (.writing o') = .writing o' := by simp [leakStatus, h]

theorem leakStatus_reading_ne {o o' : Owner} (h : o' ≠ o) :
    leakStatus o (.reading o') = .reading o' := by simp [leakStatus, h]

theorem leakStatus_writing_iff {o o' : Owner} {st : SlotState Owner} :
    leakStatus o st = .writing o' ↔ st = .writing o' ∧ o' ≠ o := by
  cases st with
  | writing x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus, eq_comm]
    · rw [leakStatus_writing_ne (o := o) (o' := x) hx]
      constructor
      · intro h
        refine ⟨h, ?_⟩
        intro ho
        have hxo : x = o' := by
          cases h; rfl
        exact hx (hxo.trans ho)
      · intro h
        exact h.1
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | reading x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | leaked => simp [leakStatus]

theorem leakStatus_reading_iff {o o' : Owner} {st : SlotState Owner} :
    leakStatus o st = .reading o' ↔ st = .reading o' ∧ o' ≠ o := by
  cases st with
  | reading x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus, eq_comm]
    · rw [leakStatus_reading_ne (o := o) (o' := x) hx]
      constructor
      · intro h
        refine ⟨h, ?_⟩
        intro ho
        have hxo : x = o' := by
          cases h; rfl
        exact hx (hxo.trans ho)
      · intro h
        exact h.1
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | writing x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | leaked => simp [leakStatus]

theorem leakStatus_leaked_iff {o : Owner} {st : SlotState Owner} :
    leakStatus o st = .leaked ↔ st = .leaked ∨ st = .writing o ∨ st = .reading o := by
  cases st with
  | writing x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | reading x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | leaked => simp [leakStatus]

theorem leakStatus_published_iff {o : Owner} {st : SlotState Owner} :
    leakStatus o st = .published ↔ st = .published := by
  cases st with
  | writing x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | reading x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | leaked => simp [leakStatus]

theorem leakStatus_free_iff {o : Owner} {st : SlotState Owner} :
    leakStatus o st = .free ↔ st = .free := by
  cases st with
  | writing x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | reading x =>
    by_cases hx : x = o
    · subst hx
      simp [leakStatus]
    · simp [leakStatus, hx]
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | leaked => simp [leakStatus]

theorem leakPayload_leaked {o : Owner} {st : SlotState Owner} {p : Option Payload}
    (h : leakStatus o st = .leaked) : leakPayload o st p = none := by
  unfold leakPayload
  rw [h]

theorem leakPayload_of_not_leaked {o : Owner} {st : SlotState Owner} {p : Option Payload}
    (h : leakStatus o st ≠ .leaked) : leakPayload o st p = p := by
  unfold leakPayload
  split
  · contradiction
  · rfl

theorem leakOwned_status (s : State Owner Payload slots) (o : Owner) (i : Fin slots) :
    (leakOwned s o).status i = leakStatus o (s.status i) :=
  rfl

theorem leakOwned_payload (s : State Owner Payload slots) (o : Owner) (i : Fin slots) :
    (leakOwned s o).payload i = leakPayload o (s.status i) (s.payload i) :=
  rfl

/-! ## Transitions at the successful-CAS point -/

/-- Point update of a function (the core library does not provide
`pointUpdate` without Mathlib). -/
def pointUpdate {α β : Type} [DecidableEq α] (f : α → β) (a : α) (b : β) : α → β := fun x =>
  if x = a then b else f x

@[simp]
theorem pointUpdate_same {α β : Type} [DecidableEq α] (f : α → β) (a : α) (b : β) :
    pointUpdate f a b a = b := by simp [pointUpdate]

@[simp]
theorem pointUpdate_ne {α β : Type} [DecidableEq α] (f : α → β) {a x : α} (b : β) (h : x ≠ a) :
    pointUpdate f a b x = f x := by simp [pointUpdate, h]

/-- Operation labels. -/
inductive Op where
  | reserve
  | cancel
  | publish
  | receive
  | release
  | requeue
  | crash
  deriving Repr, DecidableEq

/-- One successful abstract transition, labelled by the client operation.  A
transition records the effect at the successful queue-cell compare-exchange;
the client operation's return value is not part of the state relation.

The corrupt and full constructors are defensive: they model the checks the
implementation performs, but `Step.inv` proves they are unreachable from an
invariant state. -/
inductive Step (slotSize dataLimit freeLimit : Nat) :
    State Owner Payload slots → State Owner Payload slots → Op → Prop
  |
  reserve (s : State Owner Payload slots) (o : Owner) (v : Payload) (i : Fin slots)
    (rest : List (Fin slots)) (hfree : s.freeq = i :: rest) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i (.writing o)
        payload := pointUpdate s.payload i (some v)
        freeq := rest
        reservations := ⟨o, i⟩ :: s.reservations }
      .reserve
  |
  cancelRecycled (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlim : s.freePushed < freeLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .free
        payload := pointUpdate s.payload i none
        freeq := i :: s.freeq
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
        freePushed := s.freePushed + 1 }
      .cancel
  |
  cancelLeaked (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlim : freeLimit ≤ s.freePushed) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .leaked
        payload := pointUpdate s.payload i none
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }
      .cancel
  |
  publishOk (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : len ≤ slotSize) (hlim : s.dataPushed < dataLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .published
        dataq := s.dataq ++ [⟨i, len⟩]
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
        dataPushed := s.dataPushed + 1 }
      .publish
  |
  publishTooLargeRecycled (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : slotSize < len) (hlim : s.freePushed < freeLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .free
        payload := pointUpdate s.payload i none
        freeq := i :: s.freeq
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
        freePushed := s.freePushed + 1 }
      .publish
  |
  publishTooLargeLeaked (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : slotSize < len) (hlim : freeLimit ≤ s.freePushed) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .leaked
        payload := pointUpdate s.payload i none
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }
      .publish
  |
  publishExhaustedRecycled (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : len ≤ slotSize) (hexh : dataLimit ≤ s.dataPushed)
    (hlim : s.freePushed < freeLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .free
        payload := pointUpdate s.payload i none
        freeq := i :: s.freeq
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
        freePushed := s.freePushed + 1 }
      .publish
  |
  publishExhaustedLeaked (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : len ≤ slotSize) (hexh : dataLimit ≤ s.dataPushed)
    (hlim : freeLimit ≤ s.freePushed) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .leaked
        payload := pointUpdate s.payload i none
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }
      .publish
  |
  publishFull (s : State Owner Payload slots) (o : Owner) (i : Fin slots)
    (r : Reservation Owner slots) (len : Nat) (hres : r ∈ s.reservations) (howner : r.owner = o)
    (hslot : r.slot = i) (hlen : len ≤ slotSize) (hfull : s.dataq.length = slots) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status i .leaked
        payload := pointUpdate s.payload i none
        reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }
      .publish
  |
  receive (s : State Owner Payload slots) (o : Owner) (d : Descriptor slots)
    (rest : List (Descriptor slots)) (hdataq : s.dataq = d :: rest) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status d.slot (.reading o)
        dataq := rest
        messages := ⟨o, d.slot, d.len⟩ :: s.messages }
      .receive
  |
  receiveCorrupt (s : State Owner Payload slots) (o : Owner) (d : Descriptor slots)
    (rest : List (Descriptor slots)) (hdataq : s.dataq = d :: rest) (hbad : slotSize < d.len) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status d.slot .leaked
        payload := pointUpdate s.payload d.slot none
        dataq := rest }
      .receive
  |
  requeueOk (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hm : m ∈ s.messages) (howner : m.owner = o) (hlen : m.len ≤ slotSize)
    (hlim : s.dataPushed < dataLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .published
        dataq := s.dataq ++ [⟨m.slot, m.len⟩]
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
        dataPushed := s.dataPushed + 1 }
      .requeue
  |
  requeueExhaustedLeaked (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hm : m ∈ s.messages) (howner : m.owner = o) (hexh : dataLimit ≤ s.dataPushed) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .leaked
        payload := pointUpdate s.payload m.slot none
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }
      .requeue
  |
  requeueCorrupt (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hm : m ∈ s.messages) (howner : m.owner = o) (hbad : slotSize < m.len) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .leaked
        payload := pointUpdate s.payload m.slot none
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }
      .requeue
  |
  requeueFull (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hm : m ∈ s.messages) (howner : m.owner = o) (hfull : s.dataq.length = slots) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .leaked
        payload := pointUpdate s.payload m.slot none
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }
      .requeue
  |
  releaseRecycled (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hmsg : m ∈ s.messages) (howner : m.owner = o) (hlim : s.freePushed < freeLimit) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .free
        payload := pointUpdate s.payload m.slot none
        freeq := m.slot :: s.freeq
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
        freePushed := s.freePushed + 1 }
      .release
  |
  releaseLeaked (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hmsg : m ∈ s.messages) (howner : m.owner = o) (hlim : freeLimit ≤ s.freePushed) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .leaked
        payload := pointUpdate s.payload m.slot none
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }
      .release
  |
  releaseCorrupt (s : State Owner Payload slots) (o : Owner) (m : Message Owner slots)
    (hmsg : m ∈ s.messages) (howner : m.owner = o) (hbad : slotSize < m.len) :
    Step slotSize dataLimit freeLimit s
      { s with
        status := pointUpdate s.status m.slot .leaked
        payload := pointUpdate s.payload m.slot none
        messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }
      .release
  |
  crash (s : State Owner Payload slots) (o : Owner) :
    Step slotSize dataLimit freeLimit s (leakOwned s o) .crash

/-! ## Invariant preservation -/

omit [DecidableEq Owner] in
theorem reserve_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {v : Payload} {i : Fin slots} {rest : List (Fin slots)}
    (h : Inv slotSize dataLimit freeLimit s) (hfree : s.freeq = i :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i (.writing o)
          payload := pointUpdate s.payload i (some v)
          freeq := rest
          reservations := ⟨o, i⟩ :: s.reservations }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_free : s.status i = .free :=
    h.freeq_status i
      (by
        rw [hfree]; exact List.mem_cons_self)
  have hi_not_dataq : i ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_free] at hp
    cases hp
  have hi_not_res : i ∉ s.reservations.map Reservation.slot := by
    intro hmem
    obtain ⟨r, hr, hrs⟩ := List.mem_map.mp hmem
    have hp := h.res_status r hr
    rw [hrs] at hp
    rw [hi_free] at hp
    cases hp
  have hi_not_msg : i ∉ s.messages.map Message.slot := by
    intro hmem
    obtain ⟨m, hm, hms⟩ := List.mem_map.mp hmem
    have hp := h.msg_status m hm
    rw [hms] at hp
    rw [hi_free] at hp
    cases hp
  have hrest_nodup : rest.Nodup := by
    have hnd := h.freeq_nodup
    rw [hfree] at hnd
    exact (List.nodup_cons.mp hnd).2
  refine
    { freeq_nodup := hrest_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := ?_
      dataq_status := ?_
      published_complete := ?_
      dataq_len := ?_
      res_nodup := ?_
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ i := by
      intro hji
      have hmem : i ∈ rest := by simpa [hji] using hj
      have hnd := h.freeq_nodup
      rw [hfree] at hnd
      exact (List.nodup_cons.mp hnd).1 hmem
    have hold :=
      h.freeq_status j
        (by
          rw [hfree]; exact List.mem_cons_of_mem i hj)
    simpa [pointUpdate, hji] using hold
  · intro j hst
    by_cases hji : j = i
    · rw [hji] at hst
      simp [pointUpdate] at hst
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      have hmem := h.free_complete j hold
      rw [hfree] at hmem
      exact (List.mem_cons.mp hmem).resolve_left hji
  · exact h.dataq_nodup
  · intro d hd
    have hne : d.slot ≠ i := by
      intro heq
      exact
        hi_not_dataq
          (by
            rw [List.mem_map]; exact ⟨d, hd, heq⟩)
    simpa [pointUpdate, hne] using h.dataq_status d hd
  · intro j hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    exact h.published_complete j hold
  · exact h.dataq_len
  · have hnd : (List.map Reservation.slot (⟨o, i⟩ :: s.reservations)).Nodup := by
      rw [List.map_cons, List.nodup_cons]
      exact ⟨hi_not_res, h.res_nodup⟩
    simpa using hnd
  · intro r hr
    rcases List.mem_cons.mp hr with rfl | hr_old
    · simp [pointUpdate]
    · have hne : r.slot ≠ i := by
        intro heq
        exact
          hi_not_res
            (by
              rw [List.mem_map]; exact ⟨r, hr_old, heq⟩)
      simpa [pointUpdate, hne] using h.res_status r hr_old
  · intro j o' hst
    by_cases hji : j = i
    · have hst' : SlotState.writing o = SlotState.writing o' := by
        simpa [pointUpdate, hji] using hst
      cases hst'
      refine ⟨⟨o, i⟩, List.mem_cons_self, ?_, rfl⟩
      exact hji.symm
    · have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
      obtain ⟨r, hr, hrs, hro⟩ := h.writing_complete j o' hold
      refine ⟨r, List.mem_cons_of_mem _ hr, ?_, hro⟩
      exact hrs
  · exact h.msg_nodup
  · intro m hm
    have hne : m.slot ≠ i := by
      intro heq
      exact
        hi_not_msg
          (by
            rw [List.mem_map]; exact ⟨m, hm, heq⟩)
    simpa [pointUpdate, hne] using h.msg_status m hm
  · intro j o' hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    exact h.reading_complete j o' hold
  · exact h.msg_len
  · intro j hst
    by_cases hji : j = i
    · rw [hji] at hst
      simp [pointUpdate] at hst
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      have hp := h.payload_free j hold
      simpa [pointUpdate, hji] using hp
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      subst heq
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    have hp := h.payload_leaked j hold
    simpa [pointUpdate, hji] using hp
  · intro j hnf hnl
    by_cases hji : j = i
    · subst j
      exact ⟨v, by simp [pointUpdate]⟩
    · have hold : s.status j ≠ .free := by
        intro hf
        apply hnf
        simpa [pointUpdate, hji] using hf
      have holdl : s.status j ≠ .leaked := by
        intro hl
        apply hnl
        simpa [pointUpdate, hji] using hl
      obtain ⟨val, hv⟩ := h.payload_live j hold holdl
      exact ⟨val, by simpa [pointUpdate, hji] using hv⟩

omit [DecidableEq Owner] in
private theorem cancelRecycled_inv_impl {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .free
          payload := pointUpdate s.payload i none
          freeq := i :: s.freeq
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          freePushed := s.freePushed + 1 }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_writing : s.status i = .writing r.owner := by
    rw [← hslot]
    exact h.res_status r hres
  have hi_not_freeq : i ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status i hmem
    rw [hi_writing] at hf
    cases hf
  have hi_not_dataq : i ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_writing] at hp
    cases hp
  have hi_not_msg : i ∉ s.messages.map Message.slot := by
    intro hmem
    obtain ⟨m, hm, hms⟩ := List.mem_map.mp hmem
    have hp := h.msg_status m hm
    rw [hms] at hp
    rw [hi_writing] at hp
    cases hp
  refine
    { freeq_nodup := ?_
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := h.dataq_nodup
      dataq_status := ?_
      published_complete := ?_
      dataq_len := h.dataq_len
      res_nodup := ?_
      res_status := ?_
      writing_complete := ?_
      msg_nodup := h.msg_nodup
      msg_status := ?_
      reading_complete := ?_
      msg_len := h.msg_len
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := by simpa using Nat.succ_le_of_lt hlim }
  · rw [List.nodup_cons]
    exact ⟨hi_not_freeq, h.freeq_nodup⟩
  · intro j hj
    rcases List.mem_cons.mp hj with rfl | hj_old
    · simp [pointUpdate]
    · have hne : j ≠ i := by
        intro heq
        exact hi_not_freeq (by simpa [heq] using hj_old)
      have hf := h.freeq_status j hj_old
      simpa [pointUpdate, hne] using hf
  · intro j hst
    by_cases hji : j = i
    · rw [hji]
      exact List.mem_cons_self
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      exact List.mem_cons_of_mem i (h.free_complete j hold)
  · intro d hd
    have hne : d.slot ≠ i := by
      intro heq
      exact
        hi_not_dataq
          (by
            rw [List.mem_map]; exact ⟨d, hd, heq⟩)
    simpa [pointUpdate, hne] using h.dataq_status d hd
  · intro j hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    exact h.published_complete j hold
  · have hmap :
      (List.map Reservation.slot (s.reservations.filter (fun r' => r'.slot ≠ i))) =
        List.filter (fun j : Fin slots => j ≠ i) (List.map Reservation.slot s.reservations) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.res_nodup
  · intro r' hr'
    have hr_old : r' ∈ s.reservations := (List.mem_filter.mp hr').1
    have hne : r'.slot ≠ i := of_decide_eq_true (List.mem_filter.mp hr').2
    simpa [pointUpdate, hne] using h.res_status r' hr_old
  · intro j o' hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    obtain ⟨r', hr', hrs, hro⟩ := h.writing_complete j o' hold
    have hne : r'.slot ≠ i := by
      intro heq
      apply hji
      rw [← hrs]
      exact heq
    exact ⟨r', List.mem_filter.mpr ⟨hr', by simp [hne]⟩, hrs, hro⟩
  · intro m hm
    have hne : m.slot ≠ i := by
      intro heq
      exact
        hi_not_msg
          (by
            rw [List.mem_map]; exact ⟨m, hm, heq⟩)
    simpa [pointUpdate, hne] using h.msg_status m hm
  · intro j o' hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    exact h.reading_complete j o' hold
  · intro j hst
    by_cases hji : j = i
    · rw [hji]
      simp [pointUpdate]
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      have hp := h.payload_free j hold
      simpa [pointUpdate, hji] using hp
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    have hp := h.payload_leaked j hold
    simpa [pointUpdate, hji] using hp
  · intro j hnf hnl
    by_cases hji : j = i
    · rw [hji] at hnf
      simp [pointUpdate] at hnf
    · have hold : s.status j ≠ .free := by
        intro hf
        apply hnf
        simpa [pointUpdate, hji] using hf
      have holdl : s.status j ≠ .leaked := by
        intro hl
        apply hnl
        simpa [pointUpdate, hji] using hl
      obtain ⟨val, hv⟩ := h.payload_live j hold holdl
      exact ⟨val, by simpa [pointUpdate, hji] using hv⟩

omit [DecidableEq Owner] in
theorem cancelRecycled_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .free
          payload := pointUpdate s.payload i none
          freeq := i :: s.freeq
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          freePushed := s.freePushed + 1 }) :
    Inv slotSize dataLimit freeLimit s' :=
  cancelRecycled_inv_impl (_o := o) h hres hslot hlim hs'

omit [DecidableEq Owner] in
theorem cancelLeaked_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {_o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .leaked
          payload := pointUpdate s.payload i none
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_writing : s.status i = .writing r.owner := by
    rw [← hslot]
    exact h.res_status r hres
  have hi_not_freeq : i ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status i hmem
    rw [hi_writing] at hf
    cases hf
  have hi_not_dataq : i ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_writing] at hp
    cases hp
  have hi_not_msg : i ∉ s.messages.map Message.slot := by
    intro hmem
    obtain ⟨m, hm, hms⟩ := List.mem_map.mp hmem
    have hp := h.msg_status m hm
    rw [hms] at hp
    rw [hi_writing] at hp
    cases hp
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := h.dataq_nodup
      dataq_status := ?_
      published_complete := ?_
      dataq_len := h.dataq_len
      res_nodup := ?_
      res_status := ?_
      writing_complete := ?_
      msg_nodup := h.msg_nodup
      msg_status := ?_
      reading_complete := ?_
      msg_len := h.msg_len
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ i := by
      intro heq
      exact hi_not_freeq (by simpa [heq] using hj)
    have hf := h.freeq_status j hj
    simpa [pointUpdate, hji] using hf
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.free_complete j hold
  · intro d hd
    have hne : d.slot ≠ i := by
      intro heq
      exact
        hi_not_dataq
          (by
            rw [List.mem_map]; exact ⟨d, hd, heq⟩)
    simpa [pointUpdate, hne] using h.dataq_status d hd
  · intro j hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    exact h.published_complete j hold
  · have hmap :
      (List.map Reservation.slot (s.reservations.filter (fun r' => r'.slot ≠ i))) =
        List.filter (fun j : Fin slots => j ≠ i) (List.map Reservation.slot s.reservations) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.res_nodup
  · intro r' hr'
    have hr_old : r' ∈ s.reservations := (List.mem_filter.mp hr').1
    have hne : r'.slot ≠ i := of_decide_eq_true (List.mem_filter.mp hr').2
    simpa [pointUpdate, hne] using h.res_status r' hr_old
  · intro j o' hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    obtain ⟨r', hr', hrs, hro⟩ := h.writing_complete j o' hold
    have hne : r'.slot ≠ i := by
      intro heq
      apply hji
      rw [← hrs]
      exact heq
    exact ⟨r', List.mem_filter.mpr ⟨hr', by simp [hne]⟩, hrs, hro⟩
  · intro m hm
    have hne : m.slot ≠ i := by
      intro heq
      exact
        hi_not_msg
          (by
            rw [List.mem_map]; exact ⟨m, hm, heq⟩)
    simpa [pointUpdate, hne] using h.msg_status m hm
  · intro j o' hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    exact h.reading_complete j o' hold
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    have hp := h.payload_free j hold
    simpa [pointUpdate, hji] using hp
  · intro j hst
    by_cases hji : j = i
    · rw [hji]
      simp [pointUpdate]
    · have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
      have hp := h.payload_leaked j hold
      simpa [pointUpdate, hji] using hp
  · intro j hnf hnl
    have hji : j ≠ i := by
      intro heq
      apply hnl
      rw [heq]
      simp [pointUpdate]
    have hold : s.status j ≠ .free := by
      intro hf
      apply hnf
      simpa [pointUpdate, hji] using hf
    have holdl : s.status j ≠ .leaked := by
      intro hl
      apply hnl
      simpa [pointUpdate, hji] using hl
    obtain ⟨val, hv⟩ := h.payload_live j hold holdl
    exact ⟨val, by simpa [pointUpdate, hji] using hv⟩

omit [DecidableEq Owner] in
theorem publishOk_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {_o : Owner} {i : Fin slots} {r : Reservation Owner slots} {len : Nat}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hlen : len ≤ slotSize) (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .published
          dataq := s.dataq ++ [⟨i, len⟩]
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          dataPushed := s.dataPushed + 1 }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_writing : s.status i = .writing r.owner := by
    rw [← hslot]
    exact h.res_status r hres
  have hi_not_freeq : i ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status i hmem
    rw [hi_writing] at hf
    cases hf
  have hi_not_dataq : i ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_writing] at hp
    cases hp
  have hi_not_msg : i ∉ s.messages.map Message.slot := by
    intro hmem
    obtain ⟨m, hm, hms⟩ := List.mem_map.mp hmem
    have hp := h.msg_status m hm
    rw [hms] at hp
    rw [hi_writing] at hp
    cases hp
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := ?_
      dataq_status := ?_
      published_complete := ?_
      dataq_len := ?_
      res_nodup := ?_
      res_status := ?_
      writing_complete := ?_
      msg_nodup := h.msg_nodup
      msg_status := ?_
      reading_complete := ?_
      msg_len := h.msg_len
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := by simpa using Nat.succ_le_of_lt hlim
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ i := by
      intro heq
      exact hi_not_freeq (by simpa [heq] using hj)
    have hf := h.freeq_status j hj
    simpa [pointUpdate, hji] using hf
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.free_complete j hold
  · rw [List.map_append, List.map_singleton]
    rw [List.nodup_append]
    refine ⟨h.dataq_nodup, by simp, ?_⟩
    intro a ha b hb
    simp at hb
    subst hb
    intro heq
    exact hi_not_dataq (by simpa [heq] using ha)
  · intro d hd
    rcases (by simpa using hd : d ∈ s.dataq ∨ d = ⟨i, len⟩) with hd_old | hd_new
    · have hdi : d.slot ≠ i := by
        intro heq
        exact
          hi_not_dataq
            (by
              rw [List.mem_map]; exact ⟨d, hd_old, heq⟩)
      simpa [pointUpdate, hdi] using h.dataq_status d hd_old
    · rw [hd_new]
      simp [pointUpdate]
  · intro j hj
    by_cases hji : j = i
    · refine ⟨⟨i, len⟩, by simp, ?_⟩
      exact hji.symm
    · have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
      obtain ⟨d, hd, hds⟩ := h.published_complete j hold
      exact ⟨d, by simp [hd], hds⟩
  · intro d hd
    rcases (by simpa using hd : d ∈ s.dataq ∨ d = ⟨i, len⟩) with hd_old | hd_new
    · exact h.dataq_len d hd_old
    · rw [hd_new]
      exact hlen
  · have hmap :
      (List.map Reservation.slot (s.reservations.filter (fun r' => r'.slot ≠ i))) =
        List.filter (fun j : Fin slots => j ≠ i) (List.map Reservation.slot s.reservations) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.res_nodup
  · intro r' hr'
    have hr_old : r' ∈ s.reservations := (List.mem_filter.mp hr').1
    have hne : r'.slot ≠ i := of_decide_eq_true (List.mem_filter.mp hr').2
    simpa [pointUpdate, hne] using h.res_status r' hr_old
  · intro j o' hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    obtain ⟨r', hr', hrs, hro⟩ := h.writing_complete j o' hold
    have hne : r'.slot ≠ i := by
      intro heq
      apply hji
      rw [← hrs]
      exact heq
    exact ⟨r', List.mem_filter.mpr ⟨hr', by simp [hne]⟩, hrs, hro⟩
  · intro m hm
    have hne : m.slot ≠ i := by
      intro heq
      exact
        hi_not_msg
          (by
            rw [List.mem_map]; exact ⟨m, hm, heq⟩)
    simpa [pointUpdate, hne] using h.msg_status m hm
  · intro j o' hj
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    exact h.reading_complete j o' hold
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.payload_free j hold
  · intro j hst
    have hji : j ≠ i := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    exact h.payload_leaked j hold
  · intro j hnf hnl
    have hold : s.status j ≠ .free := by
      intro hf
      apply hnf
      by_cases hji : j = i
      · rw [hji] at hf
        rw [hi_writing] at hf
        cases hf
      · simpa [pointUpdate, hji] using hf
    have holdl : s.status j ≠ .leaked := by
      intro hl
      apply hnl
      by_cases hji : j = i
      · rw [hji] at hl
        rw [hi_writing] at hl
        cases hl
      · simpa [pointUpdate, hji] using hl
    exact h.payload_live j hold holdl

omit [DecidableEq Owner] in
theorem receive_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {d : Descriptor slots} {rest : List (Descriptor slots)}
    (h : Inv slotSize dataLimit freeLimit s) (hdataq : s.dataq = d :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status d.slot (.reading o)
          dataq := rest
          messages := ⟨o, d.slot, d.len⟩ :: s.messages }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hd_mem : d ∈ s.dataq := by
    rw [hdataq]; exact List.mem_cons_self
  have hd_published : s.status d.slot = .published := h.dataq_status d hd_mem
  have hd_len : d.len ≤ slotSize := h.dataq_len d hd_mem
  have hrest_nodup : (List.map Descriptor.slot rest).Nodup := by
    have hnd := h.dataq_nodup
    rw [hdataq, List.map_cons] at hnd
    exact (List.nodup_cons.mp hnd).2
  have hd_not_rest : d.slot ∉ List.map Descriptor.slot rest := by
    have hnd := h.dataq_nodup
    rw [hdataq, List.map_cons] at hnd
    exact (List.nodup_cons.mp hnd).1
  have hd_not_freeq : d.slot ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status d.slot hmem
    rw [hd_published] at hf
    cases hf
  have hd_not_res : d.slot ∉ s.reservations.map Reservation.slot := by
    intro hmem
    obtain ⟨r, hr, hrs⟩ := List.mem_map.mp hmem
    have hp := h.res_status r hr
    rw [hrs] at hp
    rw [hd_published] at hp
    cases hp
  have hd_not_msg : d.slot ∉ s.messages.map Message.slot := by
    intro hmem
    obtain ⟨m, hm, hms⟩ := List.mem_map.mp hmem
    have hp := h.msg_status m hm
    rw [hms] at hp
    rw [hd_published] at hp
    cases hp
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := ?_
      dataq_status := ?_
      published_complete := ?_
      dataq_len := ?_
      res_nodup := h.res_nodup
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ d.slot := by
      intro heq
      exact hd_not_freeq (by simpa [heq] using hj)
    have hf := h.freeq_status j hj
    simpa [pointUpdate, hji] using hf
  · intro j hst
    have hji : j ≠ d.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.free_complete j hold
  · exact hrest_nodup
  · intro d' hd'
    have hne : d'.slot ≠ d.slot := by
      intro heq
      exact
        hd_not_rest
          (by
            rw [List.mem_map]; exact ⟨d', hd', heq⟩)
    simpa [pointUpdate, hne] using
      h.dataq_status d'
        (by
          rw [hdataq]; exact List.mem_cons_of_mem d hd')
  · intro j hj
    have hji : j ≠ d.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    obtain ⟨d', hd', hds⟩ := h.published_complete j hold
    have hd'_not_d : d' ≠ d := by
      intro heq
      apply hji
      rw [← hds]
      rw [heq]
    have hd'_rest : d' ∈ rest := by
      have hmem : d' ∈ d :: rest := by simpa [hdataq] using hd'
      exact (List.mem_cons.mp hmem).resolve_left hd'_not_d
    exact
      ⟨d', by
        change d' ∈ rest; exact hd'_rest, hds⟩
  · intro d' hd'
    exact
      h.dataq_len d'
        (by
          rw [hdataq]; exact List.mem_cons_of_mem d hd')
  · intro r hr
    have hne : r.slot ≠ d.slot := by
      intro heq
      exact
        hd_not_res
          (by
            rw [List.mem_map]; exact ⟨r, hr, heq⟩)
    simpa [pointUpdate, hne] using h.res_status r hr
  · intro j o' hst
    have hji : j ≠ d.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    exact h.writing_complete j o' hold
  · change (List.map Message.slot (⟨o, d.slot, d.len⟩ :: s.messages)).Nodup
    rw [List.map_cons, List.nodup_cons]
    exact ⟨by simpa using hd_not_msg, h.msg_nodup⟩
  · intro m hm
    rcases List.mem_cons.mp hm with rfl | hm_old
    · simp [pointUpdate]
    · have hne : m.slot ≠ d.slot := by
        intro heq
        exact
          hd_not_msg
            (by
              rw [List.mem_map]; exact ⟨m, hm_old, heq⟩)
      simpa [pointUpdate, hne] using h.msg_status m hm_old
  · intro j o' hj
    by_cases hji : j = d.slot
    · have htmp : SlotState.reading o = SlotState.reading o' := by simpa [pointUpdate, hji] using hj
      cases htmp
      refine ⟨⟨o, d.slot, d.len⟩, ?_, ?_, rfl⟩
      · change _ ∈ (⟨o, d.slot, d.len⟩ :: s.messages)
        exact List.mem_cons_self
      · exact hji.symm
    · have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
      obtain ⟨m, hm, hms, hmo⟩ := h.reading_complete j o' hold
      exact ⟨m, List.mem_cons_of_mem _ hm, hms, hmo⟩
  · intro m hm
    rcases List.mem_cons.mp hm with rfl | hm_old
    · exact hd_len
    · exact h.msg_len m hm_old
  · intro j hst
    have hji : j ≠ d.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.payload_free j hold
  · intro j hst
    have hji : j ≠ d.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    exact h.payload_leaked j hold
  · intro j hnf hnl
    by_cases hji : j = d.slot
    · subst j
      have hl :=
        h.payload_live d.slot
          (by
            rw [hd_published]; simp)
          (by
            rw [hd_published]; simp)
      exact hl
    · have hold : s.status j ≠ .free := by
        intro hf
        apply hnf
        simpa [pointUpdate, hji] using hf
      have holdl : s.status j ≠ .leaked := by
        intro hl
        apply hnl
        simpa [pointUpdate, hji] using hl
      exact h.payload_live j hold holdl

omit [DecidableEq Owner] in
theorem releaseRecycled_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {_o : Owner} {m : Message Owner slots} (h : Inv slotSize dataLimit freeLimit s)
    (hmsg : m ∈ s.messages) (hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .free
          payload := pointUpdate s.payload m.slot none
          freeq := m.slot :: s.freeq
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          freePushed := s.freePushed + 1 }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_reading : s.status m.slot = .reading m.owner := h.msg_status m hmsg
  have hi_not_freeq : m.slot ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status m.slot hmem
    rw [hi_reading] at hf
    cases hf
  have hi_not_dataq : m.slot ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_reading] at hp
    cases hp
  have hi_not_res : m.slot ∉ s.reservations.map Reservation.slot := by
    intro hmem
    obtain ⟨r, hr, hrs⟩ := List.mem_map.mp hmem
    have hp := h.res_status r hr
    rw [hrs] at hp
    rw [hi_reading] at hp
    cases hp
  refine
    { freeq_nodup := ?_
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := h.dataq_nodup
      dataq_status := ?_
      published_complete := ?_
      dataq_len := h.dataq_len
      res_nodup := h.res_nodup
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := by simpa using Nat.succ_le_of_lt hlim }
  · rw [List.nodup_cons]
    exact ⟨hi_not_freeq, h.freeq_nodup⟩
  · intro j hj
    rcases List.mem_cons.mp hj with rfl | hj_old
    · simp [pointUpdate]
    · have hne : j ≠ m.slot := by
        intro heq
        exact hi_not_freeq (by simpa [heq] using hj_old)
      have hf := h.freeq_status j hj_old
      simpa [pointUpdate, hne] using hf
  · intro j hst
    by_cases hji : j = m.slot
    · rw [hji]
      exact List.mem_cons_self
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      exact List.mem_cons_of_mem m.slot (h.free_complete j hold)
  · intro d hd
    have hne : d.slot ≠ m.slot := by
      intro heq
      exact
        hi_not_dataq
          (by
            rw [List.mem_map]; exact ⟨d, hd, heq⟩)
    simpa [pointUpdate, hne] using h.dataq_status d hd
  · intro j hj
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    exact h.published_complete j hold
  · intro r hr
    have hne : r.slot ≠ m.slot := by
      intro heq
      exact
        hi_not_res
          (by
            rw [List.mem_map]; exact ⟨r, hr, heq⟩)
    simpa [pointUpdate, hne] using h.res_status r hr
  · intro j o' hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    exact h.writing_complete j o' hold
  · have hmap :
      (List.map Message.slot (s.messages.filter (fun m' => m'.slot ≠ m.slot))) =
        List.filter (fun j : Fin slots => j ≠ m.slot) (List.map Message.slot s.messages) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.msg_nodup
  · intro m' hm'
    have hm_old : m' ∈ s.messages := (List.mem_filter.mp hm').1
    have hne : m'.slot ≠ m.slot := of_decide_eq_true (List.mem_filter.mp hm').2
    simpa [pointUpdate, hne] using h.msg_status m' hm_old
  · intro j o' hj
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    obtain ⟨m', hm', hms, hmo⟩ := h.reading_complete j o' hold
    have hne : m'.slot ≠ m.slot := by
      intro heq
      apply hji
      rw [← hms]
      exact heq
    exact ⟨m', List.mem_filter.mpr ⟨hm', by simp [hne]⟩, hms, hmo⟩
  · intro m' hm'
    exact h.msg_len m' (List.mem_filter.mp hm').1
  · intro j hst
    by_cases hji : j = m.slot
    · rw [hji]
      simp [pointUpdate]
    · have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
      have hp := h.payload_free j hold
      simpa [pointUpdate, hji] using hp
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    have hp := h.payload_leaked j hold
    simpa [pointUpdate, hji] using hp
  · intro j hnf hnl
    by_cases hji : j = m.slot
    · rw [hji] at hnf
      simp [pointUpdate] at hnf
    · have hold : s.status j ≠ .free := by
        intro hf
        apply hnf
        simpa [pointUpdate, hji] using hf
      have holdl : s.status j ≠ .leaked := by
        intro hl
        apply hnl
        simpa [pointUpdate, hji] using hl
      obtain ⟨val, hv⟩ := h.payload_live j hold holdl
      exact ⟨val, by simpa [pointUpdate, hji] using hv⟩

omit [DecidableEq Owner] in
theorem releaseLeaked_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {_o : Owner} {m : Message Owner slots} (h : Inv slotSize dataLimit freeLimit s)
    (hmsg : m ∈ s.messages)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .leaked
          payload := pointUpdate s.payload m.slot none
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_reading : s.status m.slot = .reading m.owner := h.msg_status m hmsg
  have hi_not_freeq : m.slot ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status m.slot hmem
    rw [hi_reading] at hf
    cases hf
  have hi_not_dataq : m.slot ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_reading] at hp
    cases hp
  have hi_not_res : m.slot ∉ s.reservations.map Reservation.slot := by
    intro hmem
    obtain ⟨r, hr, hrs⟩ := List.mem_map.mp hmem
    have hp := h.res_status r hr
    rw [hrs] at hp
    rw [hi_reading] at hp
    cases hp
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := h.dataq_nodup
      dataq_status := ?_
      published_complete := ?_
      dataq_len := h.dataq_len
      res_nodup := h.res_nodup
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ m.slot := by
      intro heq
      exact hi_not_freeq (by simpa [heq] using hj)
    have hf := h.freeq_status j hj
    simpa [pointUpdate, hji] using hf
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.free_complete j hold
  · intro d hd
    have hne : d.slot ≠ m.slot := by
      intro heq
      exact
        hi_not_dataq
          (by
            rw [List.mem_map]; exact ⟨d, hd, heq⟩)
    simpa [pointUpdate, hne] using h.dataq_status d hd
  · intro j hj
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
    exact h.published_complete j hold
  · intro r hr
    have hne : r.slot ≠ m.slot := by
      intro heq
      exact
        hi_not_res
          (by
            rw [List.mem_map]; exact ⟨r, hr, heq⟩)
    simpa [pointUpdate, hne] using h.res_status r hr
  · intro j o' hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    exact h.writing_complete j o' hold
  · have hmap :
      (List.map Message.slot (s.messages.filter (fun m' => m'.slot ≠ m.slot))) =
        List.filter (fun j : Fin slots => j ≠ m.slot) (List.map Message.slot s.messages) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.msg_nodup
  · intro m' hm'
    have hm_old : m' ∈ s.messages := (List.mem_filter.mp hm').1
    have hne : m'.slot ≠ m.slot := of_decide_eq_true (List.mem_filter.mp hm').2
    simpa [pointUpdate, hne] using h.msg_status m' hm_old
  · intro j o' hj
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    obtain ⟨m', hm', hms, hmo⟩ := h.reading_complete j o' hold
    have hne : m'.slot ≠ m.slot := by
      intro heq
      apply hji
      rw [← hms]
      exact heq
    exact ⟨m', List.mem_filter.mpr ⟨hm', by simp [hne]⟩, hms, hmo⟩
  · intro m' hm'
    exact h.msg_len m' (List.mem_filter.mp hm').1
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    simpa [pointUpdate, hji] using h.payload_free j hold
  · intro j hst
    by_cases hji : j = m.slot
    · rw [hji]
      simp [pointUpdate]
    · have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
      have hp := h.payload_leaked j hold
      simpa [pointUpdate, hji] using hp
  · intro j hnf hnl
    have hji : j ≠ m.slot := by
      intro heq
      apply hnl
      rw [heq]
      simp [pointUpdate]
    have hold : s.status j ≠ .free := by
      intro hf
      apply hnf
      simpa [pointUpdate, hji] using hf
    have holdl : s.status j ≠ .leaked := by
      intro hl
      apply hnl
      simpa [pointUpdate, hji] using hl
    obtain ⟨val, hv⟩ := h.payload_live j hold holdl
    exact ⟨val, by simpa [pointUpdate, hji] using hv⟩

omit [DecidableEq Owner] in
theorem requeueOk_inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {m : Message Owner slots} (h : Inv slotSize dataLimit freeLimit s) (hm : m ∈ s.messages)
    (hlen : m.len ≤ slotSize) (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    Inv slotSize dataLimit freeLimit s' := by
  subst hs'
  have hi_reading : s.status m.slot = .reading m.owner := h.msg_status m hm
  have hi_not_freeq : m.slot ∉ s.freeq := by
    intro hmem
    have hf := h.freeq_status m.slot hmem
    rw [hi_reading] at hf
    cases hf
  have hi_not_dataq : m.slot ∉ s.dataq.map Descriptor.slot := by
    intro hmem
    obtain ⟨d, hd, hds⟩ := List.mem_map.mp hmem
    have hp := h.dataq_status d hd
    rw [hds] at hp
    rw [hi_reading] at hp
    cases hp
  have hi_not_res : m.slot ∉ s.reservations.map Reservation.slot := by
    intro hmem
    obtain ⟨r, hr, hrs⟩ := List.mem_map.mp hmem
    have hp := h.res_status r hr
    rw [hrs] at hp
    rw [hi_reading] at hp
    cases hp
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := ?_
      dataq_status := ?_
      published_complete := ?_
      dataq_len := ?_
      res_nodup := h.res_nodup
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := by simpa using Nat.succ_le_of_lt hlim
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hji : j ≠ m.slot := by
      intro heq
      exact hi_not_freeq (by simpa [heq] using hj)
    have hf := h.freeq_status j hj
    simpa [pointUpdate, hji] using hf
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.free_complete j hold
  · rw [List.map_append, List.map_singleton]
    rw [List.nodup_append]
    refine ⟨h.dataq_nodup, by simp, ?_⟩
    intro a ha b hb
    simp at hb
    subst hb
    intro heq
    exact hi_not_dataq (by simpa [heq] using ha)
  · intro d hd
    rcases (by simpa using hd : d ∈ s.dataq ∨ d = ⟨m.slot, m.len⟩) with hd_old | hd_new
    · have hdi : d.slot ≠ m.slot := by
        intro heq
        exact
          hi_not_dataq
            (by
              rw [List.mem_map]; exact ⟨d, hd_old, heq⟩)
      simpa [pointUpdate, hdi] using h.dataq_status d hd_old
    · rw [hd_new]
      simp [pointUpdate]
  · intro j hj
    by_cases hji : j = m.slot
    · refine ⟨⟨m.slot, m.len⟩, by simp, ?_⟩
      exact hji.symm
    · have hold : s.status j = .published := by simpa [pointUpdate, hji] using hj
      obtain ⟨d, hd, hds⟩ := h.published_complete j hold
      exact ⟨d, by simp [hd], hds⟩
  · intro d hd
    rcases (by simpa using hd : d ∈ s.dataq ∨ d = ⟨m.slot, m.len⟩) with hd_old | hd_new
    · exact h.dataq_len d hd_old
    · rw [hd_new]
      exact hlen
  · intro r hr
    have hne : r.slot ≠ m.slot := by
      intro heq
      exact
        hi_not_res
          (by
            rw [List.mem_map]; exact ⟨r, hr, heq⟩)
    simpa [pointUpdate, hne] using h.res_status r hr
  · intro j o' hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .writing o' := by simpa [pointUpdate, hji] using hst
    exact h.writing_complete j o' hold
  · have hmap :
      (List.map Message.slot (s.messages.filter (fun m' => m'.slot ≠ m.slot))) =
        List.filter (fun j : Fin slots => j ≠ m.slot) (List.map Message.slot s.messages) := by
      rw [List.filter_map]
      rfl
    rw [hmap]
    exact List.Pairwise.filter _ h.msg_nodup
  · intro m' hm'
    have hm_old : m' ∈ s.messages := (List.mem_filter.mp hm').1
    have hne : m'.slot ≠ m.slot := of_decide_eq_true (List.mem_filter.mp hm').2
    simpa [pointUpdate, hne] using h.msg_status m' hm_old
  · intro j o' hj
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hj
      simp [pointUpdate] at hj
    have hold : s.status j = .reading o' := by simpa [pointUpdate, hji] using hj
    obtain ⟨m', hm', hms, hmo⟩ := h.reading_complete j o' hold
    have hne : m'.slot ≠ m.slot := by
      intro heq
      apply hji
      rw [← hms]
      exact heq
    exact ⟨m', List.mem_filter.mpr ⟨hm', by simp [hne]⟩, hms, hmo⟩
  · intro m' hm'
    exact h.msg_len m' (List.mem_filter.mp hm').1
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .free := by simpa [pointUpdate, hji] using hst
    exact h.payload_free j hold
  · intro j hst
    have hji : j ≠ m.slot := by
      intro heq
      rw [heq] at hst
      simp [pointUpdate] at hst
    have hold : s.status j = .leaked := by simpa [pointUpdate, hji] using hst
    exact h.payload_leaked j hold
  · intro j hnf hnl
    have hold : s.status j ≠ .free := by
      intro hf
      apply hnf
      by_cases hji : j = m.slot
      · rw [hji] at hf
        rw [hi_reading] at hf
        cases hf
      · simpa [pointUpdate, hji] using hf
    have holdl : s.status j ≠ .leaked := by
      intro hl
      apply hnl
      by_cases hji : j = m.slot
      · rw [hji] at hl
        rw [hi_reading] at hl
        cases hl
      · simpa [pointUpdate, hji] using hl
    exact h.payload_live j hold holdl

theorem leakOwned_inv {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    {o : Owner} (h : Inv slotSize dataLimit freeLimit s) :
    Inv slotSize dataLimit freeLimit (leakOwned s o) := by
  refine
    { freeq_nodup := h.freeq_nodup
      freeq_status := ?_
      free_complete := ?_
      dataq_nodup := h.dataq_nodup
      dataq_status := ?_
      published_complete := ?_
      dataq_len := h.dataq_len
      res_nodup := ?_
      res_status := ?_
      writing_complete := ?_
      msg_nodup := ?_
      msg_status := ?_
      reading_complete := ?_
      msg_len := ?_
      payload_free := ?_
      payload_leaked := ?_
      payload_live := ?_
      dataPushed_le := h.dataPushed_le
      freePushed_le := h.freePushed_le }
  · intro j hj
    have hf := h.freeq_status j hj
    rw [leakOwned_status, hf]
    rfl
  · intro j hst
    have hf : s.status j = .free := (leakStatus_free_iff).1 hst
    exact h.free_complete j hf
  · intro d hd
    have hp := h.dataq_status d hd
    rw [leakOwned_status, hp]
    rfl
  · intro j hj
    have hp : s.status j = .published := (leakStatus_published_iff).1 hj
    exact h.published_complete j hp
  · simpa [leakOwned] using
      List.Nodup.sublist
        (List.Sublist.map Reservation.slot
          (List.filter_sublist (p := fun r : Reservation Owner slots => r.owner ≠ o)))
        h.res_nodup
  · intro r hr
    have hr_old : r ∈ s.reservations := (List.mem_filter.mp hr).1
    have hro : r.owner ≠ o := of_decide_eq_true (List.mem_filter.mp hr).2
    have hs := h.res_status r hr_old
    rw [leakOwned_status, hs, leakStatus_writing_ne hro]
  · intro j o' hst
    have hst' := (leakStatus_writing_iff (o := o) (o' := o')).1 hst
    obtain ⟨hrs, hoo⟩ := hst'
    obtain ⟨r, hr, hslot, howner⟩ := h.writing_complete j o' hrs
    refine ⟨r, ?_, hslot, howner⟩
    exact List.mem_filter.mpr ⟨hr, by simp [howner, hoo]⟩
  · simpa [leakOwned] using
      List.Nodup.sublist
        (List.Sublist.map Message.slot
          (List.filter_sublist (p := fun m : Message Owner slots => m.owner ≠ o)))
        h.msg_nodup
  · intro m hm
    have hm_old : m ∈ s.messages := (List.mem_filter.mp hm).1
    have hmo : m.owner ≠ o := of_decide_eq_true (List.mem_filter.mp hm).2
    have hs := h.msg_status m hm_old
    rw [leakOwned_status, hs, leakStatus_reading_ne hmo]
  · intro j o' hst
    have hst' := (leakStatus_reading_iff (o := o) (o' := o')).1 hst
    obtain ⟨hrs, hoo⟩ := hst'
    obtain ⟨m, hm, hslot, howner⟩ := h.reading_complete j o' hrs
    refine ⟨m, ?_, hslot, howner⟩
    exact List.mem_filter.mpr ⟨hm, by simp [howner, hoo]⟩
  · intro m hm
    simpa [leakOwned] using h.msg_len m (List.mem_filter.mp hm).1
  · intro j hst
    have hf : s.status j = .free := (leakStatus_free_iff).1 (by simpa [leakOwned] using hst)
    have hp := h.payload_free j hf
    rw [leakOwned_payload, hf, leakPayload_of_not_leaked]
    · exact hp
    · simp [leakStatus]
  · intro j hst
    rw [leakOwned_payload]
    exact leakPayload_leaked (by simpa [leakOwned] using hst)
  · intro j hnf hnl
    have hstf : s.status j ≠ .free := by
      intro hf
      apply hnf
      rw [leakOwned_status, hf]
      rfl
    have hstl : s.status j ≠ .leaked := by
      intro hl
      apply hnl
      rw [leakOwned_status, hl]
      rfl
    obtain ⟨val, hv⟩ := h.payload_live j hstf hstl
    have hls : leakStatus o (s.status j) ≠ .leaked := by
      intro hlk
      apply hnl
      rw [leakOwned_status, hlk]
    refine ⟨val, ?_⟩
    rw [leakOwned_payload, leakPayload_of_not_leaked hls]
    exact hv

/-! ## Every transition preserves the invariant -/

theorem Step.inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots} {op : Op}
    (h : Inv slotSize dataLimit freeLimit s) (hs : Step slotSize dataLimit freeLimit s s' op) :
    Inv slotSize dataLimit freeLimit s' := by
  cases hs with
  | reserve o v i rest hfree => exact reserve_inv h hfree rfl
  | cancelRecycled o i r hres howner hslot hlim =>
    exact cancelRecycled_inv (o := o) h hres hslot hlim rfl
  | cancelLeaked o i r hres howner hslot hlim => exact cancelLeaked_inv (_o := o) h hres hslot rfl
  | publishOk o i r len hres howner hslot hlen hlim =>
    exact publishOk_inv (_o := o) h hres hslot hlen hlim rfl
  | publishTooLargeRecycled o i r len hres howner hslot hlen hlim =>
    exact cancelRecycled_inv (o := o) h hres hslot hlim rfl
  | publishTooLargeLeaked o i r len hres howner hslot hlen hlim =>
    exact cancelLeaked_inv (_o := o) h hres hslot rfl
  | publishExhaustedRecycled o i r len hres howner hslot hlen hexh hlim =>
    exact cancelRecycled_inv (o := o) h hres hslot hlim rfl
  | publishExhaustedLeaked o i r len hres howner hslot hlen hexh hlim =>
    exact cancelLeaked_inv (_o := o) h hres hslot rfl
  | publishFull o i r len hres howner hslot hlen
    hfull =>
    exfalso
    have hlt := dataq_length_lt_slots_of_reservation h hres
    omega
  | receive o d rest hdataq => exact receive_inv h hdataq rfl
  | receiveCorrupt o d rest hdataq hbad =>
    exfalso
    have hle :=
      h.dataq_len d
        (by
          rw [hdataq]; exact List.mem_cons_self)
    omega
  | requeueOk o m hm howner hlen hlim => exact requeueOk_inv (m := m) h hm hlen hlim rfl
  | requeueExhaustedLeaked o m hm howner hexh => exact releaseLeaked_inv (_o := o) h hm rfl
  | requeueCorrupt o m hm howner hbad =>
    exfalso
    have hle := h.msg_len m hm
    omega
  | requeueFull o m hm howner hfull =>
    exfalso
    have hcount := counts_partition h
    have hmsg : 0 < s.messages.length := List.length_pos_of_mem hm
    omega
  | releaseRecycled o m hmsg howner hlim => exact releaseRecycled_inv (_o := o) h hmsg hlim rfl
  | releaseLeaked o m hmsg howner hlim => exact releaseLeaked_inv (_o := o) h hmsg rfl
  | releaseCorrupt o m hmsg howner hbad =>
    exfalso
    have hle := h.msg_len m hmsg
    omega
  | crash o => exact leakOwned_inv h

/-- A finite sequential run of abstract transitions. -/
inductive Steps (slotSize dataLimit freeLimit : Nat) :
    State Owner Payload slots → State Owner Payload slots → Prop
  | nil (s) : Steps slotSize dataLimit freeLimit s s
  |
  cons {s s' s''} {op} :
    Step slotSize dataLimit freeLimit s s' op →
      Steps slotSize dataLimit freeLimit s' s'' → Steps slotSize dataLimit freeLimit s s''

theorem Steps.inv {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) (hs : Steps slotSize dataLimit freeLimit s s') :
    Inv slotSize dataLimit freeLimit s' := by
  induction hs with
  | nil => exact h
  | cons hstep _ ih => exact ih (Step.inv h hstep)

omit [DecidableEq Owner] in
theorem initial_inv' {slotSize dataLimit freeLimit : Nat} :
    Inv slotSize dataLimit freeLimit (initial (Owner := Owner) (Payload := Payload) slots) :=
  initial_inv slotSize dataLimit freeLimit slots

/-! ## Ticket linearity -/

/-- Removing one key from a duplicate-free projected list removes exactly
one element. -/
private theorem filter_length_of_nodup_map {α β : Type} [DecidableEq β] (l : List α) (f : α → β)
    (a : α) (h : (l.map f).Nodup) (ha : a ∈ l) :
    (l.filter (fun x => f x ≠ f a)).length + 1 = l.length := by
  induction l with
  | nil => cases ha
  | cons x xs ih =>
    rw [List.map_cons, List.nodup_cons] at h
    by_cases hsame : f x = f a
    · have hnot : f a ∉ List.map f xs := by simpa [hsame] using h.1
      have hfilter : (xs.filter (fun y => f y ≠ f a)) = xs := by
        rw [List.filter_eq_self]
        intro y hy
        by_cases hyr : f y = f a
        · exact
            absurd
              (by
                rw [List.mem_map]; exact ⟨y, hy, hyr⟩)
              hnot
        · simp [hyr]
      have hdrop : ((x :: xs).filter (fun y => f y ≠ f a)) = xs.filter (fun y => f y ≠ f a) := by
        rw [List.filter_cons_of_neg]
        simp [hsame]
      rw [hdrop, hfilter]
      simp
    · have ha_xs : a ∈ xs := by
        rcases List.mem_cons.mp ha with rfl | hmem
        · exact absurd rfl hsame
        · exact hmem
      have hkeep :
        ((x :: xs).filter (fun y => f y ≠ f a)) = x :: xs.filter (fun y => f y ≠ f a) := by
        rw [List.filter_cons_of_pos]
        simp [hsame]
      rw [hkeep]
      simp only [List.length_cons]
      have := ih h.2 ha_xs
      omega

omit [DecidableEq Owner] in
/-- Removing one reservation id from a duplicate-free reservation list
removes exactly one element. -/
theorem reservation_filter_length {l : List (Reservation Owner slots)} {r : Reservation Owner slots}
    (h : (l.map Reservation.slot).Nodup) (hr : r ∈ l) :
    (l.filter (fun r' => r'.slot ≠ r.slot)).length + 1 = l.length :=
  filter_length_of_nodup_map l Reservation.slot r h hr

omit [DecidableEq Owner] in
/-- Removing one message id from a duplicate-free message list removes
exactly one element. -/
theorem message_filter_length {l : List (Message Owner slots)} {m : Message Owner slots}
    (h : (l.map Message.slot).Nodup) (hm : m ∈ l) :
    (l.filter (fun m' => m'.slot ≠ m.slot)).length + 1 = l.length :=
  filter_length_of_nodup_map l Message.slot m h hm

omit [DecidableEq Owner] in
/-- `reserve` creates exactly one live ticket. -/
theorem reserve_ticket_created {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {v : Payload} {i : Fin slots}
    {rest : List (Fin slots)} (_h : Inv slotSize dataLimit freeLimit s)
    (_hfree : s.freeq = i :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i (.writing o)
          payload := pointUpdate s.payload i (some v)
          freeq := rest
          reservations := ⟨o, i⟩ :: s.reservations }) :
    liveTickets s' = reservationTicket ⟨o, i⟩ :: liveTickets s := by
  subst hs'
  simp [liveTickets, reservationTicket]

omit [DecidableEq Owner] in
/-- `receive` creates exactly one live message ticket. -/
private theorem receive_ticket_created_impl {_slotSize _dataLimit _freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {d : Descriptor slots}
    {rest : List (Descriptor slots)} (_hdataq : s.dataq = d :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status d.slot (.reading o)
          dataq := rest
          messages := ⟨o, d.slot, d.len⟩ :: s.messages }) :
    (liveTickets s').length = (liveTickets s).length + 1 := by
  subst hs'
  simp [liveTickets, messageTicket]
  omega

omit [DecidableEq Owner] in
/-- `receive` creates exactly one live message ticket. -/
theorem receive_ticket_created {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {d : Descriptor slots}
    {rest : List (Descriptor slots)} (hdataq : s.dataq = d :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status d.slot (.reading o)
          dataq := rest
          messages := ⟨o, d.slot, d.len⟩ :: s.messages }) :
    (liveTickets s').length = (liveTickets s).length + 1 :=
  receive_ticket_created_impl (_slotSize := slotSize) (_dataLimit := dataLimit) (_freeLimit :=
    freeLimit) hdataq hs'

omit [DecidableEq Owner] in
/-- `publishOk` consumes exactly one live reservation ticket. -/
theorem publish_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    {len : Nat} (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations)
    (hslot : r.slot = i) (_hlen : len ≤ slotSize) (_hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .published
          dataq := s.dataq ++ [⟨i, len⟩]
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          dataPushed := s.dataPushed + 1 }) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  subst hs'
  have hfilter :
    (s.reservations.filter (fun r' => r'.slot ≠ i)).length + 1 = s.reservations.length := by
    have :=
      reservation_filter_length (r := r) (l := s.reservations) h.res_nodup
        (by simpa [hslot] using hres)
    simpa [hslot] using this
  simp only [liveTickets, List.length_append, List.length_map]
  omega

omit [DecidableEq Owner] in
/-- `cancel` consumes exactly one live reservation ticket, whether the slot
was recycled or leaked. -/
theorem cancel_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .free
          payload := pointUpdate s.payload i none
          freeq := i :: s.freeq
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          freePushed := s.freePushed + 1 }) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  subst hs'
  have hfilter :
    (s.reservations.filter (fun r' => r'.slot ≠ i)).length + 1 = s.reservations.length := by
    have :=
      reservation_filter_length (r := r) (l := s.reservations) h.res_nodup
        (by simpa [hslot] using hres)
    simpa [hslot] using this
  simp only [liveTickets, List.length_append, List.length_map]
  omega

omit [DecidableEq Owner] in
/-- The leaked form of `cancel` also consumes exactly one live ticket. -/
theorem cancel_leaked_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hres : r ∈ s.reservations) (hslot : r.slot = i)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .leaked
          payload := pointUpdate s.payload i none
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  subst hs'
  have hfilter :
    (s.reservations.filter (fun r' => r'.slot ≠ i)).length + 1 = s.reservations.length := by
    have :=
      reservation_filter_length (r := r) (l := s.reservations) h.res_nodup
        (by simpa [hslot] using hres)
    simpa [hslot] using this
  simp only [liveTickets, List.length_append, List.length_map]
  omega

omit [DecidableEq Owner] in
/-- `release` consumes exactly one live message ticket, whether the slot was
recycled or leaked. -/
theorem release_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {m : Message Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hmsg : m ∈ s.messages)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .free
          payload := pointUpdate s.payload m.slot none
          freeq := m.slot :: s.freeq
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          freePushed := s.freePushed + 1 }) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  subst hs'
  simp only [liveTickets, List.length_append, List.length_map]
  have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hmsg
  omega

omit [DecidableEq Owner] in
/-- The leaked form of `release` also consumes exactly one live ticket. -/
theorem release_leaked_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {_o : Owner} {m : Message Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hmsg : m ∈ s.messages)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .leaked
          payload := pointUpdate s.payload m.slot none
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  subst hs'
  simp only [liveTickets, List.length_append, List.length_map]
  have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hmsg
  omega

omit [DecidableEq Owner] in
/-- A successful requeue removes exactly the requeued message entry and leaves
the rest of the message table in place. -/
theorem requeueOk_consumes_message {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {m : Message Owner slots}
    (h : Inv slotSize dataLimit freeLimit s) (hm : m ∈ s.messages)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    m ∉ s'.messages ∧ s'.messages.length + 1 = s.messages.length := by
  subst hs'
  constructor
  · simp
  · have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hm
    simpa using hfilter

/-- Every requeue disposition consumes exactly one live message ticket: the
successful append, the exhausted leak, the corrupt leak, and the defensive
full leak. -/
theorem requeue_ticket_consumed {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    (hs : Step slotSize dataLimit freeLimit s s' .requeue) :
    (liveTickets s').length + 1 = (liveTickets s).length := by
  cases hs with
  | requeueOk o m hm howner hlen
    hlim =>
    simp only [liveTickets, List.length_append, List.length_map]
    have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hm
    omega
  | requeueExhaustedLeaked o m hm howner
    hexh =>
    simp only [liveTickets, List.length_append, List.length_map]
    have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hm
    omega
  | requeueCorrupt o m hm howner
    hbad =>
    simp only [liveTickets, List.length_append, List.length_map]
    have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hm
    omega
  | requeueFull o m hm howner
    hfull =>
    simp only [liveTickets, List.length_append, List.length_map]
    have hfilter := message_filter_length (m := m) (l := s.messages) h.msg_nodup hm
    omega

/-! ## Crash effects -/

theorem crash_status_eq_or_leaked (s : State Owner Payload slots) (o : Owner) (i : Fin slots) :
    (leakOwned s o).status i = s.status i ∨ (leakOwned s o).status i = .leaked := by
  rw [leakOwned_status]
  cases s.status i with
  | writing x => by_cases hx : x = o <;> simp [leakStatus, hx]
  | reading x => by_cases hx : x = o <;> simp [leakStatus, hx]
  | free => simp [leakStatus]
  | published => simp [leakStatus]
  | leaked => simp [leakStatus]

theorem crash_preserves_free (s : State Owner Payload slots) (o : Owner) {i : Fin slots}
    (h : s.status i = .free) : (leakOwned s o).status i = .free := by
  rw [leakOwned_status, h]
  rfl

theorem crash_preserves_published (s : State Owner Payload slots) (o : Owner) {i : Fin slots}
    (h : s.status i = .published) : (leakOwned s o).status i = .published := by
  rw [leakOwned_status, h]
  rfl

theorem crash_leaked_origin (s : State Owner Payload slots) (o : Owner) {i : Fin slots}
    (h : (leakOwned s o).status i = .leaked) :
    s.status i = .leaked ∨ s.status i = .writing o ∨ s.status i = .reading o := by
  rw [leakOwned_status] at h
  exact (leakStatus_leaked_iff).1 h

/-- A crash removes exactly the crashed owner's live tickets. -/
theorem crash_tickets_removed (s : State Owner Payload slots) (o : Owner) :
    liveTickets (leakOwned s o) = (liveTickets s).filter (fun t => t.owner ≠ o) := by
  simp only [liveTickets, leakOwned, List.filter_append, List.filter_map]
  rfl

/-! ## FULL is impossible for a valid token -/

omit [DecidableEq Owner] in
/-- A valid reservation leaves room for one more descriptor: the data queue
cannot be FULL before the token is published. -/
theorem publish_full_impossible {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) {r : Reservation Owner slots}
    (hr : r ∈ s.reservations) : s.dataq.length < slots :=
  dataq_length_lt_slots_of_reservation h hr

omit [DecidableEq Owner] in
/-- A valid message leaves room for one more descriptor: the data queue cannot
be FULL before the message is requeued. -/
theorem requeue_full_impossible {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) {m : Message Owner slots} (hm : m ∈ s.messages) :
    s.dataq.length < slots :=
  dataq_length_lt_slots_of_message h hm

omit [DecidableEq Owner] in
/-- A valid reservation leaves room in the free queue for its recycled id. -/
theorem recycle_full_impossible_reservation {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {r : Reservation Owner slots} (hr : r ∈ s.reservations) : s.freeq.length < slots :=
  freeq_length_lt_slots_of_reservation h hr

omit [DecidableEq Owner] in
/-- A valid message leaves room in the free queue for its recycled id. -/
theorem recycle_full_impossible_message {slotSize dataLimit freeLimit : Nat}
    {s : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    {m : Message Owner slots} (hm : m ∈ s.messages) : s.freeq.length < slots :=
  freeq_length_lt_slots_of_message h hm

omit [DecidableEq Owner] in
/-- Every descriptor in the data queue has a valid length. -/
theorem dataq_descriptor_valid {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) {d : Descriptor slots} (hd : d ∈ s.dataq) :
    d.len ≤ slotSize :=
  h.dataq_len d hd

omit [DecidableEq Owner] in
/-- Every message descriptor has a valid length. -/
theorem msg_descriptor_valid {slotSize dataLimit freeLimit : Nat} {s : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) {m : Message Owner slots} (hm : m ∈ s.messages) :
    m.len ≤ slotSize :=
  h.msg_len m hm

/-! ## Explicit disposition lemmas -/

omit [DecidableEq Owner] in
private theorem cancelRecycled_status_impl {_slotSize _dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (_hres : r ∈ s.reservations) (_howner : r.owner = o) (_hslot : r.slot = i)
    (_hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .free
          payload := pointUpdate s.payload i none
          freeq := i :: s.freeq
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          freePushed := s.freePushed + 1 }) :
    s'.status i = .free := by
  subst hs'
  simp [pointUpdate]

omit [DecidableEq Owner] in
theorem cancelRecycled_status {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (hres : r ∈ s.reservations) (howner : r.owner = o) (hslot : r.slot = i)
    (hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .free
          payload := pointUpdate s.payload i none
          freeq := i :: s.freeq
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          freePushed := s.freePushed + 1 }) :
    s'.status i = .free :=
  cancelRecycled_status_impl (_slotSize := slotSize) (_dataLimit := dataLimit) hres howner hslot
    hlim hs'

omit [DecidableEq Owner] in
private theorem cancelLeaked_status_impl {_slotSize _dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    (_hres : r ∈ s.reservations) (_howner : r.owner = o) (_hslot : r.slot = i)
    (_hlim : freeLimit ≤ s.freePushed)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .leaked
          payload := pointUpdate s.payload i none
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }) :
    s'.status i = .leaked := by
  subst hs'
  simp [pointUpdate]

omit [DecidableEq Owner] in
theorem cancelLeaked_status {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {i : Fin slots} {r : Reservation Owner slots} (hres : r ∈ s.reservations)
    (howner : r.owner = o) (hslot : r.slot = i) (hlim : freeLimit ≤ s.freePushed)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .leaked
          payload := pointUpdate s.payload i none
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i) }) :
    s'.status i = .leaked :=
  cancelLeaked_status_impl (_slotSize := slotSize) (_dataLimit := dataLimit) hres howner hslot hlim
    hs'

omit [DecidableEq Owner] in
private theorem releaseRecycled_status_impl {_slotSize _dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots}
    (_hmsg : m ∈ s.messages) (_howner : m.owner = o) (_hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .free
          payload := pointUpdate s.payload m.slot none
          freeq := m.slot :: s.freeq
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          freePushed := s.freePushed + 1 }) :
    s'.status m.slot = .free := by
  subst hs'
  simp [pointUpdate]

omit [DecidableEq Owner] in
theorem releaseRecycled_status {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots} (hmsg : m ∈ s.messages)
    (howner : m.owner = o) (hlim : s.freePushed < freeLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .free
          payload := pointUpdate s.payload m.slot none
          freeq := m.slot :: s.freeq
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          freePushed := s.freePushed + 1 }) :
    s'.status m.slot = .free :=
  releaseRecycled_status_impl (_slotSize := slotSize) (_dataLimit := dataLimit) hmsg howner hlim hs'

omit [DecidableEq Owner] in
private theorem releaseLeaked_status_impl {_slotSize _dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots}
    (_hmsg : m ∈ s.messages) (_howner : m.owner = o) (_hlim : freeLimit ≤ s.freePushed)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .leaked
          payload := pointUpdate s.payload m.slot none
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }) :
    s'.status m.slot = .leaked := by
  subst hs'
  simp [pointUpdate]

omit [DecidableEq Owner] in
theorem releaseLeaked_status {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {m : Message Owner slots} (hmsg : m ∈ s.messages) (howner : m.owner = o)
    (hlim : freeLimit ≤ s.freePushed)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .leaked
          payload := pointUpdate s.payload m.slot none
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot) }) :
    s'.status m.slot = .leaked :=
  releaseLeaked_status_impl (_slotSize := slotSize) (_dataLimit := dataLimit) hmsg howner hlim hs'

omit [DecidableEq Owner] in
private theorem requeue_payload_stable_impl {slotSize dataLimit _freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots} (_hm : m ∈ s.messages)
    (_howner : m.owner = o) (_hlen : m.len ≤ slotSize) (_hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    ∀ i, s'.payload i = s.payload i := by
  subst hs'
  intro i
  rfl

omit [DecidableEq Owner] in
/-- A successful requeue changes ownership and queue position only; every
payload stays exactly where it was. -/
theorem requeue_payload_stable {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots} (hm : m ∈ s.messages)
    (howner : m.owner = o) (hlen : m.len ≤ slotSize) (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    ∀ i, s'.payload i = s.payload i :=
  requeue_payload_stable_impl (_freeLimit := freeLimit) (_hm := hm) (_howner := howner) (_hlen :=
    hlen) (_hlim := hlim) hs'

omit [DecidableEq Owner] in
/-- Named-call compatibility for the public binders restored by the wrapper
    above. -/
example {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots} {o : Owner}
    {m : Message Owner slots} (hm : m ∈ s.messages) (howner : m.owner = o) (hlen : m.len ≤ slotSize)
    (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    ∀ i, s'.payload i = s.payload i :=
  requeue_payload_stable (freeLimit := freeLimit) (hm := hm) (howner := howner) (hlen := hlen)
    (hlim := hlim) hs'

/-- Every requeue disposition leaves the free queue unchanged. -/
theorem requeue_freeq_unchanged {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (hs : Step slotSize dataLimit freeLimit s s' .requeue) :
    s'.freeq = s.freeq := by cases hs <;> rfl

/-- Every requeue disposition leaves the reservation table unchanged. -/
theorem requeue_reservations_unchanged {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (hs : Step slotSize dataLimit freeLimit s s' .requeue) :
    s'.reservations = s.reservations := by cases hs <;> rfl

/-- A cancel transition changes exactly one slot, and that slot ends Free or
Leaked.  The live-ticket count drops by exactly one. -/
theorem cancel_disposition {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s) (hs : Step slotSize dataLimit freeLimit s s' .cancel) :
    ∃ i : Fin slots,
      (s'.status i = .free ∨ s'.status i = .leaked) ∧
        (liveTickets s').length + 1 = (liveTickets s).length := by
  cases hs with
  | cancelRecycled o i r hres howner hslot
    hlim =>
    refine
      ⟨i,
        Or.inl
          (cancelRecycled_status (slotSize := slotSize) (dataLimit := dataLimit) hres howner hslot
            hlim rfl),
        ?_⟩
    exact cancel_ticket_consumed (_o := o) h hres hslot rfl
  | cancelLeaked o i r hres howner hslot
    hlim =>
    refine
      ⟨i,
        Or.inr
          (cancelLeaked_status (slotSize := slotSize) (dataLimit := dataLimit) hres howner hslot
            hlim rfl),
        ?_⟩
    exact cancel_leaked_ticket_consumed (_o := o) h hres hslot rfl

/-- A release transition changes exactly one slot, and that slot ends Free or
Leaked.  The live-ticket count drops by exactly one. -/
theorem release_disposition {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (h : Inv slotSize dataLimit freeLimit s)
    (hs : Step slotSize dataLimit freeLimit s s' .release) :
    ∃ i : Fin slots,
      (s'.status i = .free ∨ s'.status i = .leaked) ∧
        (liveTickets s').length + 1 = (liveTickets s).length := by
  cases hs with
  | releaseRecycled o m hmsg howner
    hlim =>
    refine
      ⟨m.slot,
        Or.inl
          (releaseRecycled_status (slotSize := slotSize) (dataLimit := dataLimit) hmsg howner hlim
            rfl),
        ?_⟩
    exact release_ticket_consumed (_o := o) h hmsg rfl
  | releaseLeaked o m hmsg howner
    hlim =>
    refine
      ⟨m.slot,
        Or.inr
          (releaseLeaked_status (slotSize := slotSize) (dataLimit := dataLimit) hmsg howner hlim
            rfl),
        ?_⟩
    exact release_leaked_ticket_consumed (_o := o) h hmsg rfl
  | releaseCorrupt o m hmsg howner hbad =>
    exfalso
    have hle := h.msg_len m hmsg
    omega

/-- A Published payload is immutable across every abstract transition.  A
receive only changes the status to Reading and keeps the bytes; a release
happens only after the Reading state, so it cannot touch a Published slot. -/
theorem Step.published_payload_stable {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} {op : Op} (h : Inv slotSize dataLimit freeLimit s)
    (hs : Step slotSize dataLimit freeLimit s s' op) {i : Fin slots}
    (hp : s.status i = .published) : s'.payload i = s.payload i := by
  cases hs with
  | reserve o v j rest
    hfree =>
    have hj : j ≠ i := by
      intro heq
      have hf :=
        h.freeq_status j
          (by
            rw [hfree]; exact List.mem_cons_self)
      rw [heq, hp] at hf
      cases hf
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | cancelRecycled o j r hres howner hslot
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | cancelLeaked o j r hres howner hslot
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | publishOk o j r len hres howner hslot hlen hlim => rfl
  | publishTooLargeRecycled o j r len hres howner hslot hlen
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | publishTooLargeLeaked o j r len hres howner hslot hlen
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | publishExhaustedRecycled o j r len hres howner hslot hlen hexh
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | publishExhaustedLeaked o j r len hres howner hslot hlen hexh
    hlim =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | publishFull o j r len hres howner hslot hlen
    hfull =>
    have hj : j ≠ i := by
      intro heq
      have hw := h.res_status r hres
      rw [hslot, heq, hp] at hw
      cases hw
    have hji : i ≠ j := fun h' => hj h'.symm
    simp [pointUpdate, hji]
  | receive o d rest hdataq => rfl
  | receiveCorrupt o d rest hdataq hbad =>
    exfalso
    have hle :=
      h.dataq_len d
        (by
          rw [hdataq]; exact List.mem_cons_self)
    omega
  | requeueOk o m hm howner hlen hlim => rfl
  | requeueExhaustedLeaked o m hm howner
    hexh =>
    have hmne : m.slot ≠ i := by
      intro heq
      have hr := h.msg_status m hm
      rw [heq, hp] at hr
      cases hr
    have hmi : i ≠ m.slot := fun h' => hmne h'.symm
    simp [pointUpdate, hmi]
  | requeueCorrupt o m hm howner hbad =>
    exfalso
    have hle := h.msg_len m hm
    omega
  | requeueFull o m hm howner
    hfull =>
    have hmne : m.slot ≠ i := by
      intro heq
      have hr := h.msg_status m hm
      rw [heq, hp] at hr
      cases hr
    have hmi : i ≠ m.slot := fun h' => hmne h'.symm
    simp [pointUpdate, hmi]
  | releaseRecycled o m hmsg howner
    hlim =>
    have hm : m.slot ≠ i := by
      intro heq
      have hr := h.msg_status m hmsg
      rw [heq, hp] at hr
      cases hr
    have hmi : i ≠ m.slot := fun h' => hm h'.symm
    simp [pointUpdate, hmi]
  | releaseLeaked o m hmsg howner
    hlim =>
    have hm : m.slot ≠ i := by
      intro heq
      have hr := h.msg_status m hmsg
      rw [heq, hp] at hr
      cases hr
    have hmi : i ≠ m.slot := fun h' => hm h'.symm
    simp [pointUpdate, hmi]
  | releaseCorrupt o m hmsg howner hbad =>
    exfalso
    have hle := h.msg_len m hmsg
    omega
  | crash o =>
    rw [leakOwned_payload, hp]
    simp [leakPayload, leakStatus]

/-- A crash never changes a Published payload or a Free slot's status. -/
theorem crash_published_payload (s : State Owner Payload slots) (o : Owner) {i : Fin slots}
    (h : s.status i = .published) : (leakOwned s o).payload i = s.payload i := by
  rw [leakOwned_payload, h]
  simp [leakPayload, leakStatus]

/-! ## Recycle success and failure -/

/-- Before its free-queue horizon, a cancel recycles rather than leaks. -/
theorem cancel_recycled_of_room {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (hs : Step slotSize dataLimit freeLimit s s' .cancel)
    (hroom : s.freePushed < freeLimit) : ∃ i : Fin slots, s'.status i = .free := by
  cases hs with
  | cancelRecycled o i r hres howner hslot hlim =>
    exact
      ⟨i,
        cancelRecycled_status (slotSize := slotSize) (dataLimit := dataLimit) hres howner hslot hlim
          rfl⟩
  | cancelLeaked o i r hres howner hslot hlim => omega

/-- At or past its free-queue horizon, a cancel leaks instead of recycling. -/
theorem cancel_leaked_of_exhausted {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (hs : Step slotSize dataLimit freeLimit s s' .cancel)
    (hexh : freeLimit ≤ s.freePushed) : ∃ i : Fin slots, s'.status i = .leaked := by
  cases hs with
  | cancelRecycled o i r hres howner hslot hlim => omega
  | cancelLeaked o i r hres howner hslot hlim =>
    exact
      ⟨i,
        cancelLeaked_status (slotSize := slotSize) (dataLimit := dataLimit) hres howner hslot hlim
          rfl⟩

/-- Before its free-queue horizon, a release recycles rather than leaks. -/
theorem release_recycled_of_room {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    (hs : Step slotSize dataLimit freeLimit s s' .release) (hroom : s.freePushed < freeLimit) :
    ∃ i : Fin slots, s'.status i = .free := by
  cases hs with
  | releaseRecycled o m hmsg howner hlim =>
    exact
      ⟨m.slot,
        releaseRecycled_status (slotSize := slotSize) (dataLimit := dataLimit) hmsg howner hlim rfl⟩
  | releaseLeaked o m hmsg howner hlim => omega
  | releaseCorrupt o m hmsg howner hbad =>
    exfalso
    have hle := h.msg_len m hmsg
    omega

/-- At or past its free-queue horizon, a release leaks instead of recycling. -/
theorem release_leaked_of_exhausted {slotSize dataLimit freeLimit : Nat}
    {s s' : State Owner Payload slots} (h : Inv slotSize dataLimit freeLimit s)
    (hs : Step slotSize dataLimit freeLimit s s' .release) (hexh : freeLimit ≤ s.freePushed) :
    ∃ i : Fin slots, s'.status i = .leaked := by
  cases hs with
  | releaseRecycled o m hmsg howner hlim => omega
  | releaseLeaked o m hmsg howner hlim =>
    exact
      ⟨m.slot,
        releaseLeaked_status (slotSize := slotSize) (dataLimit := dataLimit) hmsg howner hlim rfl⟩
  | releaseCorrupt o m hmsg howner hbad =>
    exfalso
    have hle := h.msg_len m hmsg
    omega

/-! ## Queue discipline -/

omit [DecidableEq Owner] in
private theorem publishOk_appends_impl {slotSize dataLimit _freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {i : Fin slots} {r : Reservation Owner slots}
    {len : Nat} (_hres : r ∈ s.reservations) (_howner : r.owner = o) (_hslot : r.slot = i)
    (_hlen : len ≤ slotSize) (_hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .published
          dataq := s.dataq ++ [⟨i, len⟩]
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨i, len⟩] := by
  subst hs'
  rfl

omit [DecidableEq Owner] in
/-- A successful publish appends one descriptor at the tail. -/
theorem publishOk_appends {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {i : Fin slots} {r : Reservation Owner slots} {len : Nat}
    (hres : r ∈ s.reservations) (howner : r.owner = o) (hslot : r.slot = i) (hlen : len ≤ slotSize)
    (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .published
          dataq := s.dataq ++ [⟨i, len⟩]
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨i, len⟩] :=
  publishOk_appends_impl (_freeLimit := freeLimit) (_hres := hres) (_howner := howner) (_hslot :=
    hslot) (_hlen := hlen) (_hlim := hlim) hs'

omit [DecidableEq Owner] in
/-- Named-call compatibility for the public binders restored by the wrapper
    above. -/
example {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots} {o : Owner}
    {i : Fin slots} {r : Reservation Owner slots} {len : Nat} (hres : r ∈ s.reservations)
    (howner : r.owner = o) (hslot : r.slot = i) (hlen : len ≤ slotSize)
    (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status i .published
          dataq := s.dataq ++ [⟨i, len⟩]
          reservations := s.reservations.filter (fun r' => r'.slot ≠ i)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨i, len⟩] :=
  publishOk_appends (freeLimit := freeLimit) (hres := hres) (howner := howner) (hslot := hslot)
    (hlen := hlen) (hlim := hlim) hs'

omit [DecidableEq Owner] in
private theorem requeueOk_appends_impl {slotSize dataLimit _freeLimit : Nat}
    {s s' : State Owner Payload slots} {o : Owner} {m : Message Owner slots} (_hm : m ∈ s.messages)
    (_howner : m.owner = o) (_hlen : m.len ≤ slotSize) (_hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨m.slot, m.len⟩] := by
  subst hs'
  rfl

omit [DecidableEq Owner] in
/-- A successful requeue appends the received message's descriptor at the
data-queue tail without rewriting the payload. -/
theorem requeueOk_appends {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    {o : Owner} {m : Message Owner slots} (hm : m ∈ s.messages) (howner : m.owner = o)
    (hlen : m.len ≤ slotSize) (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨m.slot, m.len⟩] :=
  requeueOk_appends_impl (_freeLimit := freeLimit) (_hm := hm) (_howner := howner) (_hlen := hlen)
    (_hlim := hlim) hs'

omit [DecidableEq Owner] in
/-- Named-call compatibility for the public binders restored by the wrapper
    above. -/
example {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots} {o : Owner}
    {m : Message Owner slots} (hm : m ∈ s.messages) (howner : m.owner = o) (hlen : m.len ≤ slotSize)
    (hlim : s.dataPushed < dataLimit)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status m.slot .published
          dataq := s.dataq ++ [⟨m.slot, m.len⟩]
          messages := s.messages.filter (fun m' => m'.slot ≠ m.slot)
          dataPushed := s.dataPushed + 1 }) :
    s'.dataq = s.dataq ++ [⟨m.slot, m.len⟩] :=
  requeueOk_appends (freeLimit := freeLimit) (hm := hm) (howner := howner) (hlen := hlen) (hlim :=
    hlim) hs'

/-- Every receive (including a defensive corrupt-descriptor receive) pops the
head descriptor and leaves the tail. -/
theorem receive_pops_head {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (hs : Step slotSize dataLimit freeLimit s s' .receive) :
    ∃ (d : Descriptor slots) (rest : List (Descriptor slots)),
      s.dataq = d :: rest ∧ s'.dataq = rest := by
  cases hs with
  | receive o d rest hdataq => exact ⟨d, rest, hdataq, rfl⟩
  | receiveCorrupt o d rest hdataq hbad => exact ⟨d, rest, hdataq, rfl⟩

/-- A publish that does not enqueue either recycles the slot or leaks it. -/
theorem publish_nonok_status {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (hs : Step slotSize dataLimit freeLimit s s' .publish) (hnotok : s'.dataq = s.dataq) :
    ∃ i : Fin slots, s'.status i = .free ∨ s'.status i = .leaked := by
  cases hs with
  | publishOk o i r len hres howner hslot hlen
    hlim =>
    exfalso
    have := congrArg List.length hnotok
    simp at this
  | publishTooLargeRecycled o i r len hres howner hslot hlen hlim =>
    exact ⟨i, Or.inl (by simp [pointUpdate])⟩
  | publishTooLargeLeaked o i r len hres howner hslot hlen hlim =>
    exact ⟨i, Or.inr (by simp [pointUpdate])⟩
  | publishExhaustedRecycled o i r len hres howner hslot hlen hexh hlim =>
    exact ⟨i, Or.inl (by simp [pointUpdate])⟩
  | publishExhaustedLeaked o i r len hres howner hslot hlen hexh hlim =>
    exact ⟨i, Or.inr (by simp [pointUpdate])⟩
  | publishFull o i r len hres howner hslot hlen hfull => exact ⟨i, Or.inr (by simp [pointUpdate])⟩

/-- A requeue that does not append leaks the exact received message's slot. -/
theorem requeue_nonok_status {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots}
    (hs : Step slotSize dataLimit freeLimit s s' .requeue) (hnotok : s'.dataq = s.dataq) :
    ∃ m : Message Owner slots, m ∈ s.messages ∧ s'.status m.slot = .leaked := by
  cases hs with
  | requeueOk o m hm howner hlen hlim =>
    exfalso
    have := congrArg List.length hnotok
    simp at this
  | requeueExhaustedLeaked o m hm howner hexh => exact ⟨m, hm, by simp [pointUpdate]⟩
  | requeueCorrupt o m hm howner hbad => exact ⟨m, hm, by simp [pointUpdate]⟩
  | requeueFull o m hm howner hfull => exact ⟨m, hm, by simp [pointUpdate]⟩

omit [DecidableEq Owner] in
/-- Consumer check: `receive_ticket_created` keeps its named size and limit
    arguments even though the implementation does not need them. -/
example {slotSize dataLimit freeLimit : Nat} {s s' : State Owner Payload slots} {o : Owner}
    {d : Descriptor slots} {rest : List (Descriptor slots)} (hdataq : s.dataq = d :: rest)
    (hs' :
      s' =
        { s with
          status := pointUpdate s.status d.slot (.reading o)
          dataq := rest
          messages := ⟨o, d.slot, d.len⟩ :: s.messages }) :
    (liveTickets s').length = (liveTickets s).length + 1 :=
  receive_ticket_created (slotSize := slotSize) (dataLimit := dataLimit) (freeLimit := freeLimit)
    hdataq hs'
