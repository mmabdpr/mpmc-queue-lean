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
import Mpmc

#print axioms Mpmc.initial_inv

#print axioms Mpmc.Inv.step

#print axioms Mpmc.pushLabels_eq_range'

#print axioms Mpmc.popLabels_eq_range'

#print axioms Mpmc.pushValues_eq_map

#print axioms Mpmc.popValues_eq_map

#print axioms Mpmc.slotPos_unique

#print axioms Mpmc.push_ref

#print axioms Mpmc.pop_ref

#print axioms Mpmc.trace_fifo

#print axioms Mpmc.push_success

#print axioms Mpmc.pop_success

#print axioms Mpmc.push_help_full

#print axioms Mpmc.push_help_empty

#print axioms Mpmc.pop_help

#print axioms Mpmc.push_full

#print axioms Mpmc.pop_empty

#print axioms Mpmc.push_exhausted

#print axioms Mpmc.pop_exhausted

#print axioms Mpmc.EventStep.step

#print axioms Mpmc.EventStep.ref

#print axioms Mpmc.EventSteps.steps

#print axioms Mpmc.EventSteps.ref

#print axioms Mpmc.PendingChain.start_le_end

#print axioms Mpmc.CompletedChain.start_le_end

#print axioms Mpmc.pending_failures_le

#print axioms Mpmc.completed_failures_le

#print axioms Mpmc.pending_failures_bounded

#print axioms Mpmc.pending_failures_bounded_of_successes

#print axioms Mpmc.EventStep.cell_marker_mono

#print axioms Mpmc.EventSteps.cell_marker_mono

#print axioms Mpmc.ObservedStep.steps

#print axioms Mpmc.ObservedStep.ref

#print axioms Mpmc.ObservedSteps.steps

#print axioms Mpmc.ObservedSteps.ref

#print axioms Mpmc.ObservedSteps.toEventSteps

#print axioms Mpmc.push_load_dec

#print axioms Mpmc.pop_load_dec

#print axioms Mpmc.pushCas_event

#print axioms Mpmc.popCas_event

#print axioms Mpmc.pushHint_event

#print axioms Mpmc.popHint_event

#print axioms Mpmc.pushCas_event_of_success

#print axioms Mpmc.popCas_event_of_success

#print axioms Mpmc.pushHint_event_of_success

#print axioms Mpmc.popHint_event_of_success

#print axioms Mpmc.EventSteps.length_le_psi

#print axioms Mpmc.EventStep.psi_lt

#print axioms Mpmc.EventSteps.psi_mono

#print axioms Mpmc.EventSteps.psi_lt

#print axioms Mpmc.EventSteps.length_add_psi_le

#print axioms Mpmc.EventStep.cellClock_mono

#print axioms Mpmc.EventSteps.cellClock_mono

#print axioms Mpmc.TimedOp.lin_lt_of_ret_lt_inv

#print axioms Mpmc.History.real_time_order

#print axioms Mpmc.obsGuard_pushFull

#print axioms Mpmc.obsGuard_popEmpty

#print axioms Mpmc.obsGuard_pushExhausted

#print axioms Mpmc.obsGuard_popExhausted

#print axioms Mpmc.initShared_ref

#print axioms Mpmc.GInvoke.gref

#print axioms Mpmc.GPath.events

#print axioms Mpmc.GPath.fifo

#print axioms Mpmc.EventStep.inv

#print axioms Mpmc.initialGRef

#print axioms Mpmc.initial_fifo

#print axioms Mpmc.GPath.events_bounded

#print axioms Mpmc.EventSteps.event_of_cell_change

#print axioms Mpmc.GPath.event_of_cell_change

#print axioms Mpmc.ObsHistory.Linearizes.steps

#print axioms Mpmc.BuildHistory.real_time

#print axioms Mpmc.BuildHistory.length_le

#print axioms Mpmc.gstep_effect

#print axioms Mpmc.GPath.toExec

#print axioms Mpmc.Exec.observed

#print axioms Mpmc.Effect.stutter_to_obs

#print axioms Mpmc.push_load_full_effect_of_stutter

#print axioms Mpmc.pop_load_empty_effect_of_stutter

#print axioms Mpmc.push_hint_exhausted_effect_of_stutter

#print axioms Mpmc.pop_hint_exhausted_effect_of_stutter

#print axioms Mpmc.push_slot_full_guard

#print axioms Mpmc.pop_slot_empty_guard

#print axioms Mpmc.push_hint_exhausted_guard

#print axioms Mpmc.pop_hint_exhausted_guard

#print axioms Mpmc.threadSteps_le_length

#print axioms Mpmc.otherEvents_le_length

#print axioms Mpmc.Exec.length_eq

#print axioms Mpmc.Effect.cell_marker_eq_of_not_cellEvent

#print axioms Mpmc.Exec.cell_marker_eq_of_no_cell_events

#print axioms Mpmc.Exec.cell_event_of_marker_change

#print axioms Mpmc.EventStep.push_of_cellRef

#print axioms Mpmc.EventStep.pop_of_cellRef

#print axioms Mpmc.Step.push_sync_help

#print axioms Mpmc.Step.pop_sync_help

#print axioms Mpmc.ClientTrace.steps

#print axioms Mpmc.Effect.client_step

#print axioms Mpmc.Exec.client_trace

#print axioms Mpmc.Exec.exists_client_trace

#print axioms Mpmc.ClientScan.steps

#print axioms Mpmc.ClientTrace.toClientScan

#print axioms Mpmc.ClientTrace.toHistory_linearizes

#print axioms Mpmc.Exec.exists_obs_history

#print axioms Mpmc.push_horizon_exhausted_effect

#print axioms Mpmc.pop_horizon_exhausted_effect

#print axioms Mpmc.Exec.clientEvents_trace

#print axioms Mpmc.BuildHistory.linearizes_of_clientEvents

#print axioms Mpmc.BuildScan.append

#print axioms Mpmc.BuildScan.cons

#print axioms Mpmc.push_horizon_exhausted_phase

#print axioms Mpmc.push_horizon_tag

#print axioms Mpmc.push_load_phase

#print axioms Mpmc.push_load_tag

#print axioms Mpmc.pop_horizon_phase

#print axioms Mpmc.pop_horizon_tag

#print axioms Mpmc.pop_load_phase

#print axioms Mpmc.pop_load_tag

#print axioms Mpmc.push_cas_tag

#print axioms Mpmc.pop_cas_tag

#print axioms Mpmc.push_help_tag

#print axioms Mpmc.push_cert

#print axioms Mpmc.pop_cert

#print axioms Mpmc.load_regs

#print axioms Mpmc.gstep_tag_aux

#print axioms Mpmc.gstep_tag

#print axioms Mpmc.GStep.value_eq

#print axioms Mpmc.GStep.others

#print axioms Mpmc.Align.of_step

#print axioms Mpmc.buildScan_step

#print axioms Mpmc.finalize_clientEvents

#print axioms Mpmc.finalize_sorted

#print axioms Mpmc.buildScan_invoke

#print axioms Mpmc.GPath.buildScanExec

#print axioms Mpmc.GPath.buildHistory

#print axioms Mpmc.initial_linearizable

#print axioms Mpmc.StepClass.ret_status

#print axioms Mpmc.buildScan_step_ret_status

#print axioms Mpmc.BuildHistory.positions

#print axioms Mpmc.push_ret_outputs

#print axioms Mpmc.pop_ret_outputs

#print axioms Mpmc.push_success_regs

#print axioms Mpmc.pop_success_regs

#print axioms Mpmc.OutcomeRegs.step

#print axioms Mpmc.StepClass.ret_outputs

#print axioms Mpmc.RetObs.sound

#print axioms Mpmc.RetObs.fits_ok

#print axioms Mpmc.RetObs.ok_shift

#print axioms Mpmc.closeLin_exists

#print axioms Mpmc.closeLin_exists_id

#print axioms Mpmc.BuildScan.lin_exists

#print axioms Mpmc.BuildScan.inv

#print axioms Mpmc.exists_finalize_of_mem

#print axioms Mpmc.BuildState.close_lin_exists_id

#print axioms Mpmc.BuildState.linMem_close

#print axioms Mpmc.BuildState.threadOK_close

#print axioms Mpmc.BuildScan.lin_exists_ret

#print axioms Mpmc.closeLin_mem_of_closed

#print axioms Mpmc.GPathTrace.buildScanExec

#print axioms Mpmc.GPathTrace.buildHistory

#print axioms Mpmc.trace_linearizable

-- Shared-memory layout and ownership model.
#print axioms Mpmc.ShmLayout.payload_range_within_mapping

#print axioms Mpmc.ShmLayout.descriptor_roundtrip

#print axioms Mpmc.ShmLayout.descriptor_payload_within

#print axioms Mpmc.ShmLayout.totalBytes_lt_two_pow_63

#print axioms Mpmc.ShmLayout.layoutOK

#print axioms Mpmc.Shm.initial_inv'

#print axioms Mpmc.Shm.Step.inv

#print axioms Mpmc.Shm.Steps.inv

#print axioms Mpmc.Shm.counts_partition

#print axioms Mpmc.Shm.Inv.ids_duplicate_free

#print axioms Mpmc.Shm.Inv.liveTickets_nodup

#print axioms Mpmc.Shm.dataq_descriptor_valid

#print axioms Mpmc.Shm.msg_descriptor_valid

#print axioms Mpmc.Shm.publish_full_impossible

#print axioms Mpmc.Shm.recycle_full_impossible_reservation

#print axioms Mpmc.Shm.recycle_full_impossible_message

#print axioms Mpmc.Shm.Step.published_payload_stable

#print axioms Mpmc.Shm.crash_status_eq_or_leaked

#print axioms Mpmc.Shm.crash_preserves_free

#print axioms Mpmc.Shm.crash_preserves_published

#print axioms Mpmc.Shm.crash_tickets_removed

#print axioms Mpmc.Shm.cancel_disposition

#print axioms Mpmc.Shm.release_disposition

#print axioms Mpmc.Shm.publishOk_appends

#print axioms Mpmc.Shm.receive_pops_head

#print axioms Mpmc.Shm.publish_nonok_status
