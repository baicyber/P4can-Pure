#pragma once

// CAN TASKS / RECOVERY SUPERVISOR
// Kept in the same translation unit to preserve proven runtime behavior.

// ═══════════════════════════════════════════════════════════════
// CAN TASKS
// ═══════════════════════════════════════════════════════════════

// Recovery invalidates only observations owned by the controller that reset.
// A new global epoch still cancels in-flight TX, while freshness for an
// unaffected, physically-live bus may cross the local recovery boundary.
static uint8_t canPhysicalFreshMaskNow(uint32_t now) {
  uint8_t mask = SUMMON_BUS_NONE;
  const uint32_t lastA = lastCanAFrameMs;
  const uint32_t lastB = lastCanBFrameMs;
  if (lastA != 0 && (uint32_t)(now - lastA) <= RECOVERY_BUS_FRESH_MS)
    mask = (uint8_t)(mask | SUMMON_BUS_A);
  if (lastB != 0 && (uint32_t)(now - lastB) <= RECOVERY_BUS_FRESH_MS)
    mask = (uint8_t)(mask | SUMMON_BUS_B);
  return mask;
}

static void invalidateCanTxStateInternal(uint8_t invalidatedBusMask) {
  const uint32_t now = (uint32_t)millis();
  const uint8_t physicalFreshMask = canPhysicalFreshMaskNow(now);
  const bool barrierLocked = canTxBarrierMutex &&
                             xSemaphoreTake(canTxBarrierMutex, portMAX_DELAY) == pdTRUE;
  if (barrierLocked) {
    const uint8_t preserved = canTxPreservedFreshMaskPure(
        canTxBarrierState.freshMask, invalidatedBusMask, physicalFreshMask);
    canTxBarrierInvalidatePreservePure(canTxBarrierState, preserved);
    __atomic_store_n(&canTxFreshMaskFast, preserved, __ATOMIC_RELEASE);
    // 自动换挡：CAN 恢复时清空观察者 / 模板 / 候选，保留已消耗的刹车 epoch。
    gearShiftInvalidateInputs();
  }

  const SummonRoutePure route = activeSummonRoute();
  const SummonInvalidationPure inv =
      summonInvalidationPure(route, invalidatedBusMask);

  portENTER_CRITICAL(&stateMux);
  if (inv.invalidateDas || inv.invalidateTemplate) {
    r79ApGateSession = {};
    __atomic_add_fetch(&r79ApGateGeneration, 1u, __ATOMIC_ACQ_REL);
  }
  if (inv.invalidateDas) {
    gateAPActive = false;
    gateNOAActive = false;
    dasAutopilotStateValid = false;
    dasAutopilotState4 = 0xFF;
    dasAutoLaneChangeState = 0xFF;
    dasAutoLaneChangeStateValid = false;
    lastDASStatusMillis = 0;
  }
  if (inv.invalidateGear) {
    // Recovery clears fresh gear evidence. v3.6 R79 remains default-on until
    // a new valid D/R + manual state positively proves manual driving.
    gateParked = true;
    lastAca = false;
    acaValid = false;
    lastAcaMillis = 0;
    last280Millis = 0;
    gear118State = -1;
    gear186State = -1;
    gear118Raw = TESLA_GEAR_INVALID;
    gear186Raw = TESLA_GEAR_INVALID;
    gear118Ms = 0;
    gear186Ms = 0;
    summonGearSource = SUMMON_GEAR_NONE;
    summonGearObservedMs = 0;
  }
  if (inv.invalidateSpr) {
    sprSeen = false;
    sprValid = false;
    lastSprRaw = 0;
    lastSprMillis = 0;
  }
  if (inv.invalidateGear || inv.invalidateSpr) {
    gateSummoning = false;
  }
  if (inv.invalidateGear || inv.invalidateDas) {
    // Recovery of the signals that prove manual driving fails R79 back ON.
    r79ManualSuppression = {};
  }
  // Keep Summon monitor and the R79 manual latch coherent after source reset.
  refreshSummonDerivedStateLocked(now, barrierLocked);
  portEXIT_CRITICAL(&stateMux);

  if (inv.invalidateDas) {
    portENTER_CRITICAL(&nagTsl9Mux);
    nagTsl9State = {};
    portEXIT_CRITICAL(&nagTsl9Mux);
  }

  if (inv.invalidateTemplate) {
    portENTER_CRITICAL(&r79LabMux);
    r79LabStockValid = false;
    r79LabLastStockMs = 0;
    r79FixedQuietState = {};
    r79Mode2DelayedState = {};
    r79RetryPending = false;
    r79RetryIndex = 0;
    r79RetryOriginKind = R79LAB_TX_NONE;
    r79RetryDueMs = 0;
    r79RetryGeneration = 0u;
    r79LabLastTxValid = false;
    memset(r79LabLastStockRaw, 0, sizeof(r79LabLastStockRaw));
    portEXIT_CRITICAL(&r79LabMux);
  }
  // Keep an owned CENTER cleanup pending across controller recovery. The
  // scheduler will retry only after a fresh route-local MUX1 template arrives.
  tsl9InputRequestCancel(TSL9_INPUT_FAILURE_CAN_UNAVAILABLE_PURE, true);
  continuousApResetForEpoch(barrierLocked ? canTxBarrierState.epoch : 0u);
  driverWindowLabResetRuntimeUnderTxBarrier();
  preheatRuntimeResetUnderTxBarrier();
  summonHeartbeatOverrideResetUnderTxBarrier();

  // These transient feature requests are inexpensive to restart and are cleared
  // at either controller recovery so they cannot cross a changed CAN epoch.
  portENTER_CRITICAL(&blinkAMux);
  autoBlinkerNoaSessionResetPure(autoBlinkerNoaSessionState);
  autoBlinkerCancelPauseResetPure(autoBlinkerCancelPauseState);
  autoBlinkerClearPendingLocked();
  oneShotTurn = STALK_IDLE;
  oneShotDirect = false;
  oneShotSource = BLINKER_TX_SOURCE_NONE_PURE;
  oneShotUntil = 0;
  oneShotReleaseAt = 0;
  blinkerTxRequestState = {};
  activeTurn = STALK_IDLE;
  lastReqDir = 0;
  autoRequestLastSeenMs = 0;
  autoRetryCount = 0;
  visualBehaviorType = 0;
  visualDebugLastMs = 0;
  seen249 = false;
  realDlc = 0;
  cksumSelfTest = false;
  memset(realRaw249, 0, sizeof(realRaw249));
  portEXIT_CRITICAL(&blinkAMux);

  portENTER_CRITICAL(&ulcSnoozeMux);
  ulcSnoozePending = false;
  ulcSnoozeExpireMs = 0;
  portEXIT_CRITICAL(&ulcSnoozeMux);

  portENTER_CRITICAL(&s3xyMux);
  s3xyClearPendingActionsLocked(S3XY_PENDING_CAN_RECOVERY);
  portEXIT_CRITICAL(&s3xyMux);

  portENTER_CRITICAL(&pedalMapMux);
  pedalMapStockValid = false;
  pedalMapStockDataValid = false;
  pedalMapStockRaw = PEDAL_MAP_RAW_STOCK;
  pedalMapStockMs = 0;
  memset(pedalMapStockData, 0, sizeof(pedalMapStockData));
  // Keep the user-selected drive-session target across a transient CAN
  // recovery. The next fresh 0x334 re-establishes the template; confirmed
  // Park, explicit STOCK, or reboot owns session release.
  portEXIT_CRITICAL(&pedalMapMux);

  if ((invalidatedBusMask & SUMMON_BUS_A) != 0) {
    portENTER_CRITICAL(&autoLc293Mux);
    uiAutoLaneChangeStockAValid = false;
    uiAutoLaneChangeStockAMs = 0;
    portEXIT_CRITICAL(&autoLc293Mux);
  }
  if ((invalidatedBusMask & SUMMON_BUS_B) != 0) {
    portENTER_CRITICAL(&autoLc293Mux);
    uiAutoLaneChangeStockBValid = false;
    uiAutoLaneChangeStockBMs = 0;
    portEXIT_CRITICAL(&autoLc293Mux);
    portENTER_CRITICAL(&lab3f8Mux);
    uiDriverAssistLastRxMs = 0;
    uiUlcBlindSpotConfig = 0;
    uiAlcOffHighwayEnable = false;
    portEXIT_CRITICAL(&lab3f8Mux);
  }

  if (barrierLocked) xSemaphoreGive(canTxBarrierMutex);
}

static void invalidateNagPartySpeedState() {
  portENTER_CRITICAL(&nagCtxMux);
  nagCtx.vehicleSpeedRaw = 0;
  nagCtx.vehicleSpeedValid = false;
  nagCtx.lastVehicleSpeedMs = 0;
  portEXIT_CRITICAL(&nagCtxMux);
}

static void invalidateCanTxStateForCanARecovery() {
  invalidateNagPartySpeedState();
  invalidateCanTxStateInternal(SUMMON_BUS_A);
  if (nagTsl9Body39BSelected()) {
    portENTER_CRITICAL(&nagTsl9Mux);
    nagTsl9State = {};
    portEXIT_CRITICAL(&nagTsl9Mux);
  }
  nagExactEchoReset();
  nagHumanRuntimeReset(true);
}

static void invalidateCanTxStateForCanBRecovery() {
  const bool invalidatesNagGate = activeProfileNagGateDependsOnCanB();
  invalidateCanTxStateInternal(SUMMON_BUS_B);
  if (invalidatesNagGate) {
    nagExactEchoReset();
    nagHumanRuntimeReset(true);
  }
}

static void invalidateCanTxStateForFullRecovery() {
  p4CanExtraFresh = false;
  invalidateNagPartySpeedState();
  invalidateCanTxStateInternal(SUMMON_BUS_BOTH);
  nagExactEchoReset();
  nagHumanRuntimeReset(true);
}

static void recordTwaiBusOffSnapshot(const twai_status_info_t &st, uint32_t now) {
  CanTwaiRecoverySnapshot snap = {};
  snap.valid = true;
  snap.state = (uint8_t)st.state;
  snap.capturedMs = now;
  const uint32_t lastB = lastCanBFrameMs;
  snap.rxGapMs = lastB ? (uint32_t)(now - lastB) : 0;
  snap.msgsToTx = st.msgs_to_tx;
  snap.msgsToRx = st.msgs_to_rx;
  snap.txErrorCounter = st.tx_error_counter;
  snap.rxErrorCounter = st.rx_error_counter;
  snap.txFailedCount = st.tx_failed_count;
  snap.rxMissedCount = st.rx_missed_count;
  snap.rxOverrunCount = st.rx_overrun_count;
  snap.arbLostCount = st.arb_lost_count;
  snap.busErrorCount = st.bus_error_count;
  portENTER_CRITICAL(&canRecoveryMux);
  if (canTwaiBusOffAlertEvidence.valid) {
    snap.alertSeenMask = canTwaiBusOffAlertEvidence.seenMask;
    snap.alertBatchMask = canTwaiBusOffAlertEvidence.batchMask;
    snap.txFailedAlertAgeMs = canTwaiBusOffAlertEvidence.txFailedAgeMs;
    snap.errPassAlertAgeMs = canTwaiBusOffAlertEvidence.errPassAgeMs;
    snap.busErrorAlertAgeMs = canTwaiBusOffAlertEvidence.busErrorAgeMs;
  }
  canTwaiLastBusOffSnapshot = snap;
  portEXIT_CRITICAL(&canRecoveryMux);
}

static void canTwaiResetErrorAlertWindow() {
  portENTER_CRITICAL(&canRecoveryMux);
  canTwaiErrorAlertWindow = {};
  portEXIT_CRITICAL(&canRecoveryMux);
}

static void canTwaiObserveErrorAlerts(uint32_t errorMask, bool busOff,
                                      uint32_t now) {
  portENTER_CRITICAL(&canRecoveryMux);
  canTwaiErrorAlertWindow.seenMask |= errorMask;
  if (errorMask & TWAI_ALERT_TX_FAILED)
    canTwaiErrorAlertWindow.lastTxFailedMs = now;
  if (errorMask & TWAI_ALERT_ERR_PASS)
    canTwaiErrorAlertWindow.lastErrPassMs = now;
  if (errorMask & TWAI_ALERT_BUS_ERROR)
    canTwaiErrorAlertWindow.lastBusErrorMs = now;
  if (busOff) {
    canTwaiBusOffAlertEvidence.valid = true;
    canTwaiBusOffAlertEvidence.seenMask = canTwaiErrorAlertWindow.seenMask;
    canTwaiBusOffAlertEvidence.batchMask = errorMask;
    canTwaiBusOffAlertEvidence.txFailedAgeMs =
        (canTwaiErrorAlertWindow.seenMask & TWAI_ALERT_TX_FAILED)
            ? (uint32_t)(now - canTwaiErrorAlertWindow.lastTxFailedMs)
            : 999999UL;
    canTwaiBusOffAlertEvidence.errPassAgeMs =
        (canTwaiErrorAlertWindow.seenMask & TWAI_ALERT_ERR_PASS)
            ? (uint32_t)(now - canTwaiErrorAlertWindow.lastErrPassMs)
            : 999999UL;
    canTwaiBusOffAlertEvidence.busErrorAgeMs =
        (canTwaiErrorAlertWindow.seenMask & TWAI_ALERT_BUS_ERROR)
            ? (uint32_t)(now - canTwaiErrorAlertWindow.lastBusErrorMs)
            : 999999UL;
  }
  portEXIT_CRITICAL(&canRecoveryMux);
}

static void canBTraceFreezeBusOff(uint32_t now) {
  portENTER_CRITICAL(&canBTxTraceMux);
  const uint8_t count = canBTxTraceLiveCount;
  const uint8_t start = (uint8_t)((canBTxTraceLiveHead + CAN_B_TX_TRACE_CAPACITY - count) % CAN_B_TX_TRACE_CAPACITY);
  for (uint8_t i = 0; i < count; i++)
    canBTxTraceFrozen[i] = canBTxTraceLive[(uint8_t)((start + i) % CAN_B_TX_TRACE_CAPACITY)];
  for (uint8_t i = count; i < CAN_B_TX_TRACE_CAPACITY; i++) canBTxTraceFrozen[i] = {};
  canBTxTraceFrozenCount = count;
  canBTxTraceFrozenMs = now;
  canBTxTraceFrozenBusOffOrdinal = canTwaiBusOffCount + 1U;
  portEXIT_CRITICAL(&canBTxTraceMux);
}

static void canATraceFreezeBusOff(uint32_t now, uint8_t controllerState, uint8_t txFailConsecutive) {
  uint32_t overflowCount = 0, overflowLastMs = 0;
  uint8_t overflowFlags = 0;
  nativeARxOverflowSnapshot(overflowCount, overflowLastMs, overflowFlags);
  (void)overflowLastMs;
  (void)overflowFlags;
  const uint32_t ordinal = __atomic_add_fetch(&canANativeABusOffCount, 1U, __ATOMIC_RELAXED);
  const uint32_t lastA = lastCanAFrameMs;

  portENTER_CRITICAL(&canATxTraceMux);
  const uint8_t count = canATxTraceLiveCount;
  const uint8_t start = (uint8_t)((canATxTraceLiveHead + CAN_A_TX_TRACE_CAPACITY - count) % CAN_A_TX_TRACE_CAPACITY);
  for (uint8_t i = 0; i < count; i++)
    canATxTraceFrozen[i] = canATxTraceLive[(uint8_t)((start + i) % CAN_A_TX_TRACE_CAPACITY)];
  for (uint8_t i = count; i < CAN_A_TX_TRACE_CAPACITY; i++) canATxTraceFrozen[i] = {};
  canATxTraceFrozenCount = count;
  canATxTraceFrozenMs = now;
  canATxTraceFrozenBusOffOrdinal = ordinal;
  canALastBusOffSnapshot.valid = true;
  canALastBusOffSnapshot.capturedMs = now;
  canALastBusOffSnapshot.controllerState = controllerState;
  canALastBusOffSnapshot.txFailConsecutive = txFailConsecutive;
  canALastBusOffSnapshot.rxAgeMs = lastA ? (uint32_t)(now - lastA) : 0;
  canALastBusOffSnapshot.rxOverflowCount = overflowCount;
  canALastBusOffSnapshot.txOk = nativeATxOk;
  canALastBusOffSnapshot.txFail = nativeATxFail;
  portEXIT_CRITICAL(&canATxTraceMux);
  canBusOffPersistenceMarkDirty(CAN_BUS_OFF_BUS_A_PURE);
}

// Initialize the explicit A-route TWAI handle and publish readiness after start.
static bool nativeAInitChecked() {
  nativeAReady = p4CanReinstall(p4CanBusA(), canUsbPassive());
  if (nativeAReady) { nativeATxFailConsecutive = 0; nativeAState = 0; }
  else nativeAState = 2;
  return nativeAReady;
}

static bool nativeAReinit() {
  return nativeAInitChecked();
}

static void canTwaiHandleAlerts() {
  uint32_t twaiAlerts = 0;
  if (twai_read_alerts_v2(p4CanHandleB(), &twaiAlerts, 0) != ESP_OK || twaiAlerts == 0) return;
  const uint32_t errorAlerts = twaiAlerts &
      (TWAI_ALERT_TX_FAILED | TWAI_ALERT_ERR_PASS | TWAI_ALERT_BUS_ERROR);
  const bool busOff = (twaiAlerts & TWAI_ALERT_BUS_OFF) != 0;
  if (!(errorAlerts || busOff)) return;
  const uint32_t alertNow = (uint32_t)millis();
  canTwaiObserveErrorAlerts(errorAlerts, busOff, alertNow);
  if (busOff) {
    twai_status_info_t alertSt = {};
    canBTraceFreezeBusOff(alertNow);
    if (twai_get_status_info_v2(p4CanHandleB(), &alertSt) == ESP_OK)
      recordTwaiBusOffSnapshot(alertSt, alertNow);
  }
}

// Third controller: Party on standard profiles, Chassis on YL. YL Chassis
// remains observable; existing YL feature routes stay on Party and Body.
static void p4CanDrainExtra() {
  CanFrame frame;
  for (uint8_t count = 0; count < 32; ++count) {
    if (p4CanReadFrame(p4CanBusExtra(), &frame) != ESP_OK) break;
    __atomic_store_n(&lastCanFrameMs, (unsigned long)millis(), __ATOMIC_RELAXED);
    canUsbObserve(frame.bus, frame.can_id & 0x1fffffffUL,
        ((frame.can_id & 0x80000000UL) ? 1 : 0) |
        ((frame.can_id & 0x40000000UL) ? 2 : 0), frame.can_dlc, frame.data);
    gearHintDisplayObserveRaw(frame.bus, frame.can_id & 0x1fffffffUL, frame.can_dlc,
        (frame.can_id & 0x80000000UL) != 0, (frame.can_id & 0x40000000UL) != 0, frame.data);
    if ((frame.can_id & 0xc0000000UL) != 0) continue;
    if (p4CanOnline[p4CanBusExtra()]) p4CanExtraFresh = true;
    ffLabRx(frame.bus, frame.can_id, frame.can_dlc, frame.data);
    tpms::observe(frame.bus, (uint16_t)(frame.can_id & 0x7FFu), frame.can_dlc, frame.data);
    researchCaptureObserve(RESEARCH_CAPTURE_BUS_EXTRA, frame.can_id, frame.can_dlc, frame.data);
    driverMonitorCaptureObserve(2, frame.can_id, frame.can_dlc, frame.data);
    if (!canUsbPassive() && !activeProfileIsYl()) nagProcessNativeAFrame(frame);
  }
}

static void p4CanServiceNativeStatus(uint8_t bus, bool routeA) {
  const twai_handle_t handle = p4CanHandles[bus];
  if (!handle) return;
  uint32_t alerts = 0;
  twai_read_alerts_v2(handle, &alerts, 0);
  twai_status_info_t st = {};
  if (twai_get_status_info_v2(handle, &st) != ESP_OK) {
    p4CanOnline[bus] = false;
    if (routeA) nativeAReady = false;
    return;
  }
  p4CanPublishStatus(bus, st);
  if (routeA) {
    nativeALastControllerState = (uint8_t)st.state;
    nativeALastControllerStateMs = millis();
    // Overflow telemetry is a controller counter, never an emulated register.
    nativeARxOverflowCount = st.rx_missed_count + st.rx_overrun_count;
    canARxDiagnostics.controllerOverrunObservations = st.rx_overrun_count;
    if (alerts & TWAI_ALERT_RX_QUEUE_FULL) {
      nativeARxOverflowLastMs = millis();
      canARxDiagnosticsObserveOverflowPure(canARxDiagnostics, millis(), 0, true, false);
    }
  }
  if (st.state == TWAI_STATE_BUS_OFF) {
    if (p4CanOnline[bus]) {
      p4CanOnline[bus] = false;
      __atomic_add_fetch(&p4CanBusOffCount[bus], 1U, __ATOMIC_RELAXED);
      if (routeA) {
        nativeAReady = false;
        canATraceFreezeBusOff(millis(), (uint8_t)st.state, nativeATxFailConsecutive);
        invalidateCanTxStateForCanARecovery();
      } else {
        p4CanExtraFresh = false;
        invalidateCanTxStateForFullRecovery();
      }
    }
    if (twai_initiate_recovery_v2(handle) == ESP_OK) {
      p4CanRecoveries[bus]++;
    } else {
      p4CanRecoveryFailures[bus]++;
      requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_NATIVE_A_REINIT_FAIL);
    }
  } else if (st.state == TWAI_STATE_STOPPED && !canMaintenanceActive()) {
    if (twai_start_v2(handle) == ESP_OK) p4CanOnline[bus] = true;
    else requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_NATIVE_A_REINIT_FAIL);
  } else p4CanOnline[bus] = st.state == TWAI_STATE_RUNNING;
  if (routeA) {
    nativeAReady = p4CanOnline[bus];
    nativeAState = nativeAReady ? ((st.tx_error_counter >= 96 || st.rx_error_counter >= 96) ? 1 : 0) : 2;
  }
}

static void canTaskNativeA(void* arg) {
  P4CAN_SERIAL_PRINTLN("[CAN A] TWAI task started");
  canTaskDiagnosticsResetPure(canTaskNativeADiagnostics);
  for (;;) {
    const uint32_t loopStartMs = (uint32_t)millis();
    canTaskNativeAHeartbeatMs = loopStartMs;
    canTaskDiagnosticsHeartbeatPure(canTaskNativeADiagnostics, loopStartMs,
                                    (uint32_t)micros());
    if (canTasksStopping || canMaintenanceActive()) {
      canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                       CAN_TASK_STAGE_QUIESCE,
                                       (uint32_t)millis());
      canTaskNativeAQuiesced = true;
      while (canTasksStopping || canMaintenanceActive()) vTaskDelay(pdMS_TO_TICKS(5));
      canTaskNativeAQuiesced = false;
      continue;
    }
    p4CanDrainExtra();
    // ── BOUNDED READ LOOP ──
    // Process each TWAI frame before reading the next. The 32-frame yield
    // budget and task priority remain unchanged; saved settings cannot batch RX.
    static constexpr uint8_t NATIVE_A_PREFETCH_CAPACITY = canARxReadBatchBudgetPure();
    const uint8_t readBatchBudget = canARxReadBatchBudgetPure();
    struct CanFrame prefetched[NATIVE_A_PREFETCH_CAPACITY];
    uint32_t prefetchedRxMs[NATIVE_A_PREFETCH_CAPACITY];
    uint8_t processed = 0;
    bool noMoreFrames = false;
    canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                     CAN_TASK_STAGE_RECEIVE,
                                     (uint32_t)millis());
    while (processed < NATIVE_A_RX_BUDGET && !noMoreFrames) {
      const uint32_t countryRxEpoch = canTxEpochSnapshot();
      uint8_t batch = 0;
      while (batch < readBatchBudget &&
             processed + batch < NATIVE_A_RX_BUDGET &&
             p4CanReadFrameA(&prefetched[batch]) == ESP_OK) {
        prefetchedRxMs[batch] = (uint32_t)millis();
        const struct CanFrame &raw = prefetched[batch];
        canUsbObserve(p4CanBusA(), raw.can_id & ((raw.can_id & 0x80000000UL) ? 0x1FFFFFFFUL : 0x7FFUL),
            ((raw.can_id & 0x80000000UL) ? 1 : 0) | ((raw.can_id & 0x40000000UL) ? 2 : 0),
            raw.can_dlc, raw.data);
        gearHintDisplayObserveRaw(raw.bus, raw.can_id & 0x1fffffffUL, raw.can_dlc,
            (raw.can_id & 0x80000000UL) != 0, (raw.can_id & 0x40000000UL) != 0, raw.data);
        batch++;
      }
      if (batch == 0) break;
      noMoreFrames = batch < readBatchBudget;
      for (uint8_t bi = 0; bi < batch; ++bi) {
      canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                       CAN_TASK_STAGE_PROCESS,
                                       (uint32_t)millis());
      const struct CanFrame &rxf = prefetched[bi];
      processed++;
      const uint32_t frameNow = (uint32_t)millis();
      lastCanAFrameMs = frameNow;
      nativeARxCount++;
      canRxObserve(CAN_RX_BUS_PARTY, frameNow);
      if (canUsbPassive()) continue;
      // All downstream Model YL decoders and TX decisions expect standard
      // 11-bit DATA frames. Aggregate telemetry still counts rejected frames.
      if ((rxf.can_id & 0xC0000000UL) != 0) continue;
      const uint16_t partyId = (uint16_t)(rxf.can_id & 0x7FF);
      continuousApObserveStock(0, partyId, rxf.data, rxf.can_dlc, countryRxEpoch, prefetchedRxMs[bi]);
      ffLabRx(rxf.bus, (uint32_t)partyId, rxf.can_dlc, rxf.data);
      tpms::observe(rxf.bus, partyId, rxf.can_dlc, rxf.data);
      canTxMarkFresh(CAN_TX_FRESH_PARTY); // physical CAN A fresh in this recovery epoch
      bootCaptureObservePartyFrame(partyId, rxf.can_dlc, rxf.data);
      researchCaptureObserveParty(partyId, rxf.can_dlc, rxf.data);
      preheatRuntimeIngestPhysical(p4CanBusA(), (uint32_t)partyId, rxf.can_dlc, rxf.data);
      // 独立抓包：关闭时只是一次 bool 判断，不影响接收路径。
      ffCapObserve(p4CanBusA(), partyId, rxf.can_dlc, rxf.data);
      driverMonitorCaptureObserve(DRIVER_MONITOR_BUS_A, partyId, rxf.can_dlc, rxf.data);
      if (partyId == UI_CHASSIS_CONTROL_ID && rxf.can_dlc >= 8)
        uiAutoLaneChangeObserveAndInjectCanA(rxf);
      if (partyId == 0x7FF && rxf.can_dlc == 8) {
        countryOverrideObserve7ffCanA(rxf, countryRxEpoch);
        fsdHideObserve7ffCanA(rxf, countryRxEpoch);
      }
      if (partyId == 0x238 && rxf.can_dlc == 8)
        countryOverrideObserve238CanA(rxf, countryRxEpoch);
      if (partyId == 0x3FD && rxf.can_dlc == 8)
        visionControlObserveBody(rxf, countryRxEpoch, prefetchedRxMs[bi]);
      if (activeCanAIsParty()) {
        // Party CAN on CAN A: Nag Killer is topology-gated. Keep YL-only
        // DAS/Summon/visual-debug behavior explicitly model-gated so selecting
        // Party + Chassis on Standard 3/Y cannot accidentally enable YL paths.
        nagProcessNativeAFrame(rxf);
        if (activeProfileIsYl() && partyId == VISUAL_DEBUG_ID && rxf.can_dlc >= 8) {
          visualBehaviorType = (uint8_t)readBitsLE(rxf.data, 56, 2);
          visualDebugRxCount++;
          visualDebugLastMs = frameNow;
          evaluateAutoBlinker();
        }
      } else if (activeCanAIsBody()) {
        // Standard 3/Y Body CAN: physical turn controls and front-interior
        // door-open switch used by the optional lane-change cancel action.
        if (nagTsl9Body39BSelected())
          (void)nagProcessTsl9NativeA(rxf);
        if (partyId == UI_POWERTRAIN_ID && rxf.can_dlc == 8 && activeProfilePedalMapSupported())
          handlePedalMap334OnCanA(rxf);
        // 爆闪在跑的时候它独占 0x249：自动转向灯暂时让位，
        // 否则两条独立的计数器/CRC 流在同一 ID 上交错，SCCM 会读成乱拨杆。
        if (partyId == LEFTSTALK_ID && rxf.can_dlc >= 3 && activeTurnSignalVariant == TURN_SIGNAL_STALK &&
            !ffLightStrobeOwns249())
          handle249OnCanA(rxf.data, rxf.can_dlc);
        if (partyId == VCLEFT_SWITCH_ID && rxf.can_dlc >= 8 && activeTurnSignalVariant == TURN_SIGNAL_STALKLESS)
          handle3C2OnCanA(rxf);
        if (partyId == VCLEFT_SWITCH_ID && rxf.can_dlc >= 8 &&
            activeProfileTsl9InputOnBodyCanA()) {
          tsl9InputObserveCanA(rxf);
        }
        if (partyId == DOOR_SWITCH_ID && rxf.can_dlc >= 4)
          handle102LaneChangeCancel(rxf.data, rxf.can_dlc);
      }
      // 维护模式回读：0x339 / 0x284 都在 BODY 路（Party/Chassis 方案都走这里）。
      feifanServiceObserve(partyId, rxf.data, rxf.can_dlc);
      // 灯光功能（作者 v3.35.6 整页）：0x249/0x3E9/0x3C2/0x273/0x3F5/0x3F6
      // 都在 BODY 上，观察点必须在这里，不能放到 CAN B 的 feifanS3Observe()。
      ffLightingObserve(p4CanBusA(), partyId, rxf.can_dlc, rxf.data,
                        canTxEpochSnapshot(), (uint32_t)millis());
      }
      canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                       CAN_TASK_STAGE_RECEIVE,
                                       (uint32_t)millis());
    }

    canARxDiagnosticsCompleteLoopPure(canARxDiagnostics, processed,
                                      NATIVE_A_RX_BUDGET);
    canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                     CAN_TASK_STAGE_SERVICE,
                                     (uint32_t)millis());
    continuousApService(ContApRoute::BodyA);
    tsl9InputServiceCanA();
    // 灯光发送已改由 ffLightingTask 独立 5 ms 驱动，统一过 TX 屏障；
    // 这里不再发帧，避免 A/B 两任务在 YL 方案下重复驱动。

    // ── STATUS CHECK / RECOVERY (100 ms, as in the reference) ──
    canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                     CAN_TASK_STAGE_STATUS,
                                     (uint32_t)millis());
    unsigned long now = millis();
    if (now - lastNativeAStatusMs >= 100) {
      lastNativeAStatusMs = now;

      p4CanServiceNativeStatus(p4CanBusA(), true);
      p4CanServiceNativeStatus(p4CanBusExtra(), false);
    }

    canTaskDiagnosticsEnterStagePure(canTaskNativeADiagnostics,
                                     CAN_TASK_STAGE_DELAY,
                                     (uint32_t)millis());
    canTaskDiagnosticsFinishLoopPure(canTaskNativeADiagnostics,
                                     (uint32_t)micros());
    vTaskDelay(1);
  }
}

static void canTaskTwai(void* arg) {
  P4CAN_SERIAL_PRINTLN("[CAN B] TWAI task started");
  unsigned long lastTwaiStatusMs = 0;
  unsigned long lastNoCanWarn = 0;
  uint32_t lastQueueStatusMs = 0;

  canTaskDiagnosticsResetPure(canTaskTwaiDiagnostics);
  for (;;) {
    const uint32_t loopStartMs = (uint32_t)millis();
    canTaskTwaiHeartbeatMs = loopStartMs;
    canTaskDiagnosticsHeartbeatPure(canTaskTwaiDiagnostics, loopStartMs,
                                    (uint32_t)micros());
    if (canTasksStopping || canMaintenanceActive()) {
      feifanEapNrQuiesce();
      canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                       CAN_TASK_STAGE_QUIESCE,
                                       (uint32_t)millis());
      canTaskTwaiQuiesced = true;
      while (canTasksStopping || canMaintenanceActive()) vTaskDelay(pdMS_TO_TICKS(5));
      canTaskTwaiQuiesced = false;
      continue;
    }
    // Drain completion/error alerts before the potentially busy RX batch so
    // TX_SUCCESS observation latency stays bounded by one task loop.
    canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                     CAN_TASK_STAGE_ALERTS,
                                     (uint32_t)millis());
    canTwaiHandleAlerts();
    twai_message_t f;
    uint8_t rxBudget = 0;
    canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                     CAN_TASK_STAGE_RECEIVE,
                                     (uint32_t)millis());
    uint32_t countryRxEpoch = canTxEpochSnapshot();
    esp_err_t rxResult = p4CanReceiveRaw(p4CanBusB(), &f);
    uint32_t stockRxMs = (uint32_t)millis();
    while (rxBudget < TWAI_RX_DRAIN_BUDGET && rxResult == ESP_OK) {
      rxBudget++;
      canUsbObserve(p4CanBusB(), f.identifier, (f.extd ? 1 : 0) | (f.rtr ? 2 : 0),
                    f.data_length_code, f.data);
      gearHintDisplayObserveRaw(p4CanBusB(), f.identifier, f.data_length_code, f.extd, f.rtr, f.data);
      canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                       CAN_TASK_STAGE_PROCESS,
                                       (uint32_t)millis());
      // v3.6d2 R79 fast path: this is deliberately before millis(), RX-gap
      // accounting, capture, and normal decoding. Preserve the existing d1
      // fail-open/manual-latch authorization policy inside the fast function.
      if (!canUsbPassive() && !f.extd && !f.rtr && f.data_length_code <= 8 && f.identifier <= 0x7ff)
        continuousApObserveStock(1, (uint16_t)f.identifier, f.data, f.data_length_code, countryRxEpoch, stockRxMs);
      bool mux1StockClaimed = false;
      if (!canUsbPassive() && !f.extd && !f.rtr && f.data_length_code <= 8 && f.identifier <= 0x7ff && f.identifier == 0x3FD && f.data_length_code >= 8) {
        const uint8_t timingMux = readMuxID(f.data);
        if (f.data_length_code == 8u && timingMux == 1u)
          visionControlCacheStock(VISION_CONTROL_CHASSIS_PURE, f.data, countryRxEpoch, stockRxMs);
        const uint32_t r79FrameNowMs = (uint32_t)millis();
        mux1StockClaimed = r79ProcessStockFrame(f, timingMux, r79FrameNowMs);
      }
      // Keep the supervisor heartbeat alive even under sustained CAN B traffic.
      const uint32_t frameNow = (uint32_t)millis();
      canTaskTwaiHeartbeatMs = frameNow;
      canTaskDiagnosticsPulsePure(canTaskTwaiDiagnostics, frameNow);
      const uint32_t previousCanBFrameMs = lastCanBFrameMs;
      if (previousCanBFrameMs != 0) {
        const uint32_t rxGapMs = (uint32_t)(frameNow - previousCanBFrameMs);
        canBLastRxGapMs = rxGapMs;
        if (rxGapMs > canBMaxRxGapMs) canBMaxRxGapMs = rxGapMs;
      }
      lastCanBFrameMs = frameNow;
      canRxObserve(CAN_RX_BUS_VH, frameNow);
      // Only standard 11-bit DATA frames may reach Tesla decoders or TX paths.
      if (!canUsbPassive() && !f.extd && !f.rtr && f.data_length_code <= 8 && f.identifier <= 0x7ff) {
        canTxMarkFresh(CAN_TX_FRESH_VH);
        bootCaptureObserveVhFrame(f.identifier, f.data_length_code);
        researchCaptureObserveVh((uint16_t)f.identifier, f.data_length_code, f.data);
        ffCapObserve(p4CanBusB(), (uint16_t)f.identifier, f.data_length_code, f.data);
        preheatRuntimeIngestPhysical(p4CanBusB(), (uint32_t)f.identifier, f.data_length_code, f.data);
        ffLabRx(p4CanBusB(), (uint32_t)f.identifier, f.data_length_code, f.data);
        tpms::observe(p4CanBusB(), (uint16_t)f.identifier, f.data_length_code, f.data);
        driverMonitorCaptureObserve(DRIVER_MONITOR_BUS_B, (uint16_t)f.identifier, f.data_length_code, f.data);
        switch (f.identifier) {
        case UI_CHASSIS_CONTROL_ID:
          uiAutoLaneChangeObserveAndInjectCanB(f);
          break;
        case UI_POWERTRAIN_ID:
          // Model Y L carries the pedal-map frame on VH / CAN B. Standard 3/Y
          // Body+Chassis uses the CAN-A Body copy instead and must ignore any
          // numeric 0x334 that happens to exist on Chassis CAN.
          if (activeProfileIsYl() && activeProfilePedalMapSupported()) handlePedalMap334OnCanB(f);
          break;
        case LEFTSTALK_ID:
          if (activeProfileIsYl() && activeTurnSignalVariant == TURN_SIGNAL_STALK && f.data_length_code >= 3)
            handle249OnCanB(f.data, f.data_length_code);
          break;
        case VCLEFT_SWITCH_ID:
          if (activeProfileIsYl() && f.data_length_code >= 8)
            handleDriverWindowLab3C2CanB(f);
          if (activeProfileTsl9InputSupported() &&
              !activeProfileTsl9InputOnBodyCanA() && f.data_length_code >= 8) {
            tsl9InputObserveCanB(f);
          }
          break;
        case DOOR_SWITCH_ID:
          if (activeProfileIsYl() && f.data_length_code >= 4)
            handle102LaneChangeCancel(f.data, f.data_length_code);
          break;
        case VISUAL_DEBUG_ID:
          if (activeCanBIsChassis() && f.data_length_code >= 8) {
            visualBehaviorType = (uint8_t)readBitsLE(f.data, 56, 2);
            visualDebugRxCount++;
            visualDebugLastMs = frameNow;
            if (activeProfileAdvancedEapSupported()) evaluateAutoBlinker();
          }
          break;
        case 280:
          if (activeCanBIsChassis() && f.data_length_code >= 7) handle280(f.data);
          break;
        case 390:
          if (activeCanBIsChassis() && f.data_length_code >= 8) handle390(f.data);
          break;
        case 921:
          if (activeCanBIsChassis() && f.data_length_code >= 6) {
            (void)nagProcessTsl9Twai399(f);
            handle921(f.data, f.data_length_code);
          }
          break;
        case 0x331:
          if (activeCanBIsChassis()) {
            doInjectTlsscRestore(f);
            // EAP 防重启：记下车端确实在自己发，并缓存补丁后的载荷，
            // 供每次上电的补发窗口使用（不改变上面读改重发的行为）。
            feifanEapNrObserve331(f);
          }
          break;
        // 无限距离召唤：0x309 UI_locationStatus = 车自身 GPS，
        // 0x3DB UI_phoneLocationStatus = 手机 GPS。记住车坐标，收到手机
        // 坐标就换成车的坐标再补发一帧，车算出的人车间距恒为 0；
        // 0x3DC UI_summonGoal 的目标点不动。两帧 lat/lon 位布局一致。
        case 0x309:
          if (activeCanBIsChassis()) sruObserveCar(f);
          break;
        case 0x3DB:
          if (activeCanBIsChassis()) sruHandlePhone(f);
          break;
        case 0x3DC:
          if (activeCanBIsChassis()) sruObserveGoal(f);
          break;
        // Model YL/public-DBC reference: UI_driverAssistMapData road context.
        case 0x238:
          if (f.data_length_code >= 5) handleRoadContext238(f.data, f.data_length_code);
          countryOverrideObserve238CanB(f, countryRxEpoch);
          break;
        case 0x7FF:
          countryOverrideObserve7ffCanB(f, countryRxEpoch);
          fsdHideObserve7ffCanB(f, countryRxEpoch);
          break;

        // 1016 (SPR) is read on CAN B for both models.
        case DRIVER_ASSIST_ID:
          // Always retain stock telemetry before applying the production/research overlay.
          handle1016(f.data, f.data_length_code);
          lab3f8FrameRxMs = stockRxMs;
          lab3f8FrameRxEpoch = countryRxEpoch;
          injectDriverAssistControl(f);
          break;
        case 1021:
          if (f.data_length_code >= 8) {
            uint8_t mux = readMuxID(f.data);
            if (mux == 1) {
              r79LabObserve3fdMux1(f.data, f.data_length_code);
              const bool ulcCloneClaimed = injectUlcSnooze3fdMux1(f);
              visionControlObserveStock(f, countryRxEpoch, mux1StockClaimed || ulcCloneClaimed, stockRxMs);
            } else if (mux == 0) injectTLSSC(f);
          }
          break;

        default:
          break;
        }
        // 灯光观察：BODY 在 B 路（YL 方案）时才会有灯光帧；标准 3/Y 的
        // BODY 是 A 路，观察点在 canTaskNativeA 里。
        ffLightingObserve(p4CanBusB(), (uint16_t)f.identifier,
                          f.data_length_code, f.data, canTxEpochSnapshot(),
                          (uint32_t)millis());
        // SUPER_3CAN 移植层：0x2B6 / 0x334 / 0x229 / 0x118 / 0x257 / 0x3C2
        // 的观察与覆写统一在这里分发。所有开关默认关闭，关闭时零开销返回。
        feifanS3Observe(f.identifier, f.data, f.data_length_code);
      }
      canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                       CAN_TASK_STAGE_RECEIVE,
                                       (uint32_t)millis());
      countryRxEpoch = canTxEpochSnapshot();
      rxResult = rxBudget < TWAI_RX_DRAIN_BUDGET ? p4CanReceiveRaw(p4CanBusB(), &f) : ESP_ERR_TIMEOUT;
      stockRxMs = (uint32_t)millis();
    }

    // Refresh Summon evidence before R79 retry/periodic servicing. The 5 s
    // V2.6 PARK fallback remains gate-compatible, but d1 queue priority uses
    // fresh real gear rather than gateParked.
    canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                     CAN_TASK_STAGE_SERVICE,
                                     (uint32_t)millis());
    refreshSummonState();
    // 上电不重启第一优先：0x331 补发/回显排在 CAN B 全部注入最前面。
    // 其它周期性注入在上电头 2 s 及补发前 5 s 统一让路（feifanEapNrTxDeferActive）。
    feifanEapNrTick();
    if (!feifanEapNrTxDeferActive()) {
      driverWindowLabServiceTick();
      r79TransportTick();
      // R79 immediate/retry/periodic work always gets first access to the CAN-B
      // TX queue. TSL9 input assistance is intentionally lower priority.
      continuousApService(ContApRoute::ChassisB);
      // 灯光发送由 ffLightingTask 统一驱动（见上）。
      tsl9InputServiceCanB();
      // 电池预热：10 Hz 注入（0x082/0x347 原厂预调帧常量），在 0x331 补发之后运行。
      preheatRuntimeTick();
    }
    const uint32_t captureNow = (uint32_t)millis();
    researchCaptureTick(captureNow);
    driverMonitorCaptureTick(captureNow);
    const uint32_t queueNow = (uint32_t)millis();
    if ((uint32_t)(queueNow - lastQueueStatusMs) >= TWAI_QUEUE_TELEMETRY_PERIOD_MS) {
      lastQueueStatusMs = queueNow;
      twaiReadQueueStatus();
    }
    if (!feifanEapNrTxDeferActive()) blinkATxTick();

    // Read alerts again after RX/tick work. BUS_OFF snapshot behavior is
    // preserved; d3 additionally consumes TX_IDLE/TX_SUCCESS for diagnostics.
    canTwaiHandleAlerts();

    // TWAI status / recovery. Recovery ends in STOPPED, so explicitly
    // restart the driver instead of leaving CAN B silent after BUS_OFF.
    canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                     CAN_TASK_STAGE_STATUS,
                                     (uint32_t)millis());
    unsigned long now = millis();
    if (now - lastTwaiStatusMs >= 100) {
      lastTwaiStatusMs = now;
      twai_status_info_t st = {};
      if (twai_get_status_info_v2(p4CanHandleB(), &st) == ESP_OK) {
        p4CanCacheBStatus(st);
        p4CanPublishStatus(p4CanBusB(), st);
        if (st.state == TWAI_STATE_RUNNING) {
          twaiReady = true; p4CanOnline[p4CanBusB()] = true;
        } else if (st.state == TWAI_STATE_BUS_OFF) {
          twaiReady = false; p4CanOnline[p4CanBusB()] = false;
          canTwaiBusOffCount++;
          __atomic_add_fetch(&p4CanBusOffCount[p4CanBusB()], 1U, __ATOMIC_RELAXED);
          canTwaiLastEventReason = CAN_REC_TWAI_BUS_OFF;
          canTwaiLastEventMs = (uint32_t)now;
          uint32_t frozenOrdinal = 0, frozenMs = 0;
          portENTER_CRITICAL(&canBTxTraceMux);
          frozenOrdinal = canBTxTraceFrozenBusOffOrdinal;
          frozenMs = canBTxTraceFrozenMs;
          portEXIT_CRITICAL(&canBTxTraceMux);
          bool snapshotValid = false;
          uint32_t snapshotCapturedMs = 0;
          portENTER_CRITICAL(&canRecoveryMux);
          snapshotValid = canTwaiLastBusOffSnapshot.valid;
          snapshotCapturedMs = canTwaiLastBusOffSnapshot.capturedMs;
          portEXIT_CRITICAL(&canRecoveryMux);
          bool snapshotMatchesFrozen = snapshotValid &&
              snapshotCapturedMs == frozenMs &&
              frozenOrdinal == canTwaiBusOffCount;
          if (frozenOrdinal != canTwaiBusOffCount) {
            // Alert delivery is normally immediate. If it was missed, preserve
            // the old poll-based behavior as a fail-safe and freeze now.
            canTwaiObserveErrorAlerts(0u, true, (uint32_t)now);
            canBTraceFreezeBusOff((uint32_t)now);
            frozenMs = (uint32_t)now;
            snapshotMatchesFrozen = false;
          }
          if (!snapshotMatchesFrozen) {
            // The alert path may have frozen trace/evidence while its immediate
            // status read failed. Complete that snapshot from this poll.
            recordTwaiBusOffSnapshot(st, frozenMs);
          }
          canBusOffPersistenceMarkDirty(CAN_BUS_OFF_BUS_B_PURE);
          P4CAN_SERIAL_PRINTLN("[CAN B] TWAI bus-off -> recovery started");
          invalidateCanTxStateForCanBRecovery();
          const esp_err_t recoveryErr = twai_initiate_recovery_v2(p4CanHandleB());
          if (recoveryErr == ESP_OK) {
            p4CanRecoveries[p4CanBusB()]++;
            canTwaiLocalRecoveryStartCount++;
          } else {
            canTwaiRecoveryStartFailCount++;
            p4CanRecoveryFailures[p4CanBusB()]++;
            canTwaiLastEventReason = CAN_REC_TWAI_RECOVERY_FAIL;
            canTwaiLastEventMs = (uint32_t)now;
            P4CAN_SERIAL_PRINTF("[CAN B] TWAI recovery start failed: %s\n", esp_err_to_name(recoveryErr));
            requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_TWAI_RECOVERY_FAIL);
          }
        } else if (st.state == TWAI_STATE_STOPPED) {
          twaiReady = false; p4CanOnline[p4CanBusB()] = false;
          canTwaiStoppedCount++;
          if (canTwaiLastEventReason == CAN_REC_NONE) {
            canTwaiLastEventReason = CAN_REC_TWAI_STOPPED;
            canTwaiLastEventMs = (uint32_t)now;
          }
          invalidateCanTxStateForCanBRecovery();
          esp_err_t rs = twai_start_v2(p4CanHandleB());
          if (rs == ESP_OK) {
            canTwaiRestartOkCount++;
            canTwaiResetErrorAlertWindow();
            twaiReady = true; p4CanOnline[p4CanBusB()] = true;
            P4CAN_SERIAL_PRINTLN("[CAN B] TWAI recovery complete -> restarted");
          } else {
            canTwaiRestartFailCount++;
            canTwaiLastEventReason = CAN_REC_TWAI_RESTART_FAIL;
            canTwaiLastEventMs = (uint32_t)now;
            P4CAN_SERIAL_PRINTF("[CAN B] TWAI restart failed: %s\n", esp_err_to_name(rs));
            requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_TWAI_RESTART_FAIL);
          }
        } else {
          twaiReady = false; p4CanOnline[p4CanBusB()] = false;
        }
      }
    }

    // No-CAN warning (shared counter)
    if ((millis() - bootTime) > 20000 && canRxTotal() == 0) {
      if (millis() - lastNoCanWarn > 5000) {
        P4CAN_SERIAL_PRINTLN("No CAN frames yet on the monitored buses, staying alive.");
        lastNoCanWarn = millis();
      }
    }

    canTaskDiagnosticsEnterStagePure(canTaskTwaiDiagnostics,
                                     CAN_TASK_STAGE_DELAY,
                                     (uint32_t)millis());
    canTaskDiagnosticsFinishLoopPure(canTaskTwaiDiagnostics,
                                     (uint32_t)micros());
    vTaskDelay(1);
  }
}


// ═══════════════════════════════════════════════════════════════
// RECOVERY-ONLY CAN SUBSYSTEM SUPERVISOR
// ═══════════════════════════════════════════════════════════════

static inline bool recoveryFresh(uint32_t now, uint32_t ts, uint32_t timeoutMs) {
  return ts != 0 && (uint32_t)(now - ts) <= timeoutMs;
}

static void recordCanTaskHeartbeatTimeout(uint32_t now, bool aDead, bool bDead) {
  const uint8_t cause = aDead
      ? (bDead ? CAN_TASK_HEARTBEAT_BOTH : CAN_TASK_HEARTBEAT_A)
      : (bDead ? CAN_TASK_HEARTBEAT_B : CAN_TASK_HEARTBEAT_NONE);
  if (cause == CAN_TASK_HEARTBEAT_NONE) return;
  const uint8_t stateA = canTaskStateCode(canTaskNativeAHandle);
  const uint8_t stateB = canTaskStateCode(canTaskTwaiHandle);
  const uint32_t stackA = canTaskNativeAHandle
      ? (uint32_t)uxTaskGetStackHighWaterMark(canTaskNativeAHandle) : 0u;
  const uint32_t stackB = canTaskTwaiHandle
      ? (uint32_t)uxTaskGetStackHighWaterMark(canTaskTwaiHandle) : 0u;
  const CanTaskTimeoutSnapshotPure snapshotA = canTaskDiagnosticsSnapshotPure(
      canTaskNativeADiagnostics, now, stateA, stackA);
  const CanTaskTimeoutSnapshotPure snapshotB = canTaskDiagnosticsSnapshotPure(
      canTaskTwaiDiagnostics, now, stateB, stackB);
  portENTER_CRITICAL(&canRecoveryMux);
  // Snapshot once for the restart request that is about to be queued. The
  // supervisor may loop again before reinitialization starts.
  if (canSupervisorCommand < CAN_SUP_HARD_STALE) {
    canTaskHeartbeatLastCause = cause;
    canTaskHeartbeatLastAgeAms = snapshotA.heartbeatAgeMs;
    canTaskHeartbeatLastAgeBms = snapshotB.heartbeatAgeMs;
    canTaskHeartbeatLastSnapshotA = snapshotA;
    canTaskHeartbeatLastSnapshotB = snapshotB;
    if (cause == CAN_TASK_HEARTBEAT_A) canTaskHeartbeatTimeoutCountA++;
    else if (cause == CAN_TASK_HEARTBEAT_B) canTaskHeartbeatTimeoutCountB++;
    else canTaskHeartbeatTimeoutCountBoth++;
  }
  portEXIT_CRITICAL(&canRecoveryMux);
}

static void requestCanSubsystemRestart(uint8_t reason, uint8_t diagReason) {
  portENTER_CRITICAL(&canRecoveryMux);
  // Keep the first cause at a given supervisor priority. A higher-priority
  // request (for example MANUAL over STALE) replaces both command and cause.
  if (reason > canSupervisorCommand) {
    canSupervisorCommand = reason;
    canPendingHardDiagReason = diagReason;
  }
  portEXIT_CRITICAL(&canRecoveryMux);
}

static bool recoveryNativeAColdInit() {
  nativeAReady = false;
  p4CanExtraFresh = false;
  const bool a = nativeAInitChecked();
  const bool c = p4CanReinstall(p4CanBusExtra(), canUsbPassive());
  return a && c;
}

static bool recoveryTwaiInstallFresh() {
  twaiReady = p4CanInstall(p4CanBusB(), canUsbPassive(), TWAI_TX_QUEUE_LEN);
  if (twaiReady) {
    canTwaiResetErrorAlertWindow();
    __atomic_fetch_add(&canUsbControllerEpoch, 1U, __ATOMIC_RELAXED);
  }
  return twaiReady;
}

static bool recoveryTwaiFullReinit() {
  twaiReady = p4CanReinstall(p4CanBusB(), canUsbPassive(), TWAI_TX_QUEUE_LEN);
  if (twaiReady) {
    canTwaiResetErrorAlertWindow();
    __atomic_fetch_add(&canUsbControllerEpoch, 1U, __ATOMIC_RELAXED);
  }
  return twaiReady;
}

// Maintenance never deletes tasks while they may own controller/state locks and never
// starts a controller. OTA must not touch flash until every owner has parked.
static bool prepareCanForMaintenance() {
  const bool wasActive = __atomic_exchange_n(&canMaintenanceRequested, true, __ATOMIC_ACQ_REL);
  if (!wasActive) __atomic_store_n(&canMaintenanceSupervisorParked, false, __ATOMIC_RELEASE);
  if (!preheatSettingsQuiesceForMaintenance()) return false;
  const bool supervisorSelf = canSupervisorHandle &&
      xTaskGetCurrentTaskHandle() == canSupervisorHandle;
  if (supervisorSelf)
    __atomic_store_n(&canMaintenanceSupervisorParked, true, __ATOMIC_RELEASE);
  bool expected = false;
  if (!__atomic_compare_exchange_n(&canMaintenancePreparing, &expected, true,
                                  false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
  const auto finish = [](bool ok) {
    __atomic_store_n(&canMaintenancePreparing, false, __ATOMIC_RELEASE);
    return ok;
  };
  if (__atomic_load_n(&canMaintenanceStopped, __ATOMIC_ACQUIRE)) return finish(true);
  // Publish the hold first; then drain any sender that already owns the barrier.
  canTxAdministrativeHold = true;
  if (canTxBarrierMutex) {
    if (xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(500)) != pdTRUE) return finish(false);
    canTxAdministrativeHold = true;
    xSemaphoreGive(canTxBarrierMutex);
  }
  uint32_t started = (uint32_t)millis();
  while (canSupervisorHandle &&
         !__atomic_load_n(&canMaintenanceSupervisorParked, __ATOMIC_ACQUIRE)) {
    if ((uint32_t)((uint32_t)millis() - started) >= 2000u) return finish(false);
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  started = (uint32_t)millis();
  while ((canTaskNativeAHandle && !canTaskNativeAQuiesced) ||
         (canTaskTwaiHandle && !canTaskTwaiQuiesced)) {
    if ((uint32_t)((uint32_t)millis() - started) >= 500u) return finish(false);
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  // Both RX tasks are parked; their three physical controllers can be stopped.
  nativeAReady = false;
  twaiReady = false; p4CanOnline[p4CanBusB()] = false;
  p4CanExtraFresh = false;
  if (!p4CanStopAll()) return finish(false);
  invalidateCanTxStateForFullRecovery();
  __atomic_store_n(&canMaintenanceStopped, true, __ATOMIC_RELEASE);
  return finish(true);
}

static void resumeCanAfterFailedOta() {
  if (!canMaintenanceActive()) return;
  __atomic_store_n(&canMaintenanceRecoveryPending, canSupervisorHandle != nullptr,
                   __ATOMIC_RELEASE);
  __atomic_store_n(&canMaintenanceStopped, false, __ATOMIC_RELEASE);
  __atomic_store_n(&canMaintenanceRequested, false, __ATOMIC_RELEASE);
  if (!canSupervisorHandle) setCanTxAdministrativeHold(canTxAdministrativeRequested);
}

// ── 启动失败预算：不要无限重启 ───────────────────────────────────
// CAN bring-up 或任务创建失败时，原行为是 ESP.restart()。如果失败原因是
// 持久的（CAN 线接错、引脚/拓扑选错、驱动装不上），每次上电都会倒在同一步，
// 于是形成「重启 → 同一步失败 → 再重启」的无限循环。
// 现在：连续 3 次失败就改为降级模式 —— 不起 CAN 任务，把网络与 Web 起来，
// 并在 /api/snapshot 里标出降级原因。成功进入主循环（或已降级）后清零。
static constexpr uint8_t CAN_BOOT_FAIL_BUDGET = 3;

static void canBootFailClear() {
  rtcCanBootFailCount = 0;
  rtcCanBootFailFirstMs = 0;
}

static void restartAfterCanMaintenance() {
  for (uint8_t attempt = 0; attempt < 3u; ++attempt) {
    if (prepareCanForMaintenance()) break;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  ESP.restart();
}

static void restartP4CanSafely() {
  if (canBootDegradedMode) {
    // 已经在降级模式里：同一个上电周期内不再重启，否则又回到循环。
    P4CAN_SERIAL_PRINTLN("[BOOT] degraded mode active -> restart suppressed");
    return;
  }
  if (rtcCanBootFailCount != UINT32_MAX) rtcCanBootFailCount++;
  if (rtcCanBootFailCount >= CAN_BOOT_FAIL_BUDGET) {
    canBootDegradedMode = true;
    canBootFailClear();
    P4CAN_SERIAL_PRINTF(
        "[BOOT] CAN bring-up failed %u times in a row -> degraded mode "
        "(CAN off, web up, config editable)\n",
        (unsigned)CAN_BOOT_FAIL_BUDGET);
    return;
  }
  // A failed handshake never falls through to an uncoordinated reboot — but a
  // bounded one.
  restartAfterCanMaintenance();
}

static bool recoveryStopCanTasks() {
  if (!canTasksStopping) {
    canTaskNativeAQuiesced = false;
    canTaskTwaiQuiesced = false;
  }
  canTasksStopping = true;

  uint32_t start = (uint32_t)millis();
  while (((canTaskNativeAHandle && !canTaskNativeAQuiesced) ||
          (canTaskTwaiHandle && !canTaskTwaiQuiesced)) &&
         (uint32_t)((uint32_t)millis() - start) < 1000) {
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  if ((canTaskNativeAHandle && !canTaskNativeAQuiesced) ||
      (canTaskTwaiHandle && !canTaskTwaiQuiesced)) return false;
  TaskHandle_t a = canTaskNativeAHandle;
  TaskHandle_t b = canTaskTwaiHandle;
  canTaskNativeAHandle = nullptr;
  canTaskTwaiHandle = nullptr;
  if (a) vTaskDelete(a);
  if (b) vTaskDelete(b);

  canTasksStopping = false;
  canTaskNativeAQuiesced = false;
  canTaskTwaiQuiesced = false;
  canTaskNativeAHeartbeatMs = 0;
  canTaskTwaiHeartbeatMs = 0;
  canTaskDiagnosticsResetPure(canTaskNativeADiagnostics);
  canTaskDiagnosticsResetPure(canTaskTwaiDiagnostics);
  vTaskDelay(pdMS_TO_TICKS(RECOVERY_TASK_STOP_SETTLE_MS));
  return true;
}

static bool recoveryStartCanTasks() {
  // 上电不重启第一优先：CAN B（0x331 所在总线）先建任务、先开始收帧补发，
  // 再建 CAN A；两个任务几乎同时起，但 B 的首个 loop 会更早拿到 CPU。
  BaseType_t b = xTaskCreatePinnedToCore(canTaskTwai, "canB", 8192, nullptr, 4, &canTaskTwaiHandle, 1);
  if (b != pdPASS) {
    canTaskTwaiHandle = nullptr;
    return false;
  }
  BaseType_t a = xTaskCreatePinnedToCore(canTaskNativeA, "canA", 8192, nullptr, 5, &canTaskNativeAHandle, 1);
  if (a != pdPASS) {
    canTasksStopping = true;
    canTaskNativeAHandle = nullptr;
    return false;
  }
  return true;
}

static bool recoveryHardReinitialize(uint8_t reason, uint8_t diagReason) {
  if (canSubsystemBusy) return false;
  canSubsystemBusy = true;
  const int8_t bootCapHardIdx = bootCaptureHardStart(reason);
  canLastHardReinitReason = reason;
  canLastHardDiagReason = diagReason;
  canHardReinitCount++;
  P4CAN_SERIAL_PRINTF("[CAN SUP] hard CAN reinitialize #%lu reason=%u diag=%s\n",
                (unsigned long)canHardReinitCount, (unsigned)reason,
                canRecoveryDiagnosticReasonName(diagReason));

  // Preserve only the dashboard presentation. invalidateCanTxStateForFullRecovery()
  // still closes every functional AP/NOA gate before the controllers restart.
  portENTER_CRITICAL(&stateMux);
  apDisplayBeginHardInitPure(apDisplayHold, (uint32_t)millis());
  portEXIT_CRITICAL(&stateMux);

  if (!recoveryStopCanTasks()) {
    canHardReinitFailCount++;
    canSubsystemBusy = false;
    bootCaptureHardFinish(bootCapHardIdx, false);
    return false;
  }
  invalidateCanTxStateForFullRecovery();
  bool aOk = recoveryNativeAColdInit();
  bool bOk = recoveryTwaiFullReinit();
  // 与硬恢复同因：两路任务已在上方删除，无论控制器冷初始化是否成功，
  // 都必须重建 RX 任务，否则 USB 监听切回后 CAN 永久停收。
  const bool tasksOk = recoveryStartCanTasks();

  lastCanAFrameMs = 0;
  lastCanBFrameMs = 0;
  canInitTime = millis();
  recoveryOneBusStaleStartMs = 0;
  recoveryOneBusStaleRetryCount = 0;
  recoveryWakeAcquireStartMs = (reason == CAN_SUP_HARD_ACQUIRE || recoveryEverBothActive)
                                 ? (uint32_t)millis() : 0;
  canSubsystemBusy = false;

  if (!(aOk && bOk && tasksOk)) {
    bootCaptureHardFinish(bootCapHardIdx, false);
    canHardReinitFailCount++;
    P4CAN_SERIAL_PRINTF("[CAN SUP] hard CAN reinitialize FAILED A=%u B=%u tasks=%u\n",
                  aOk ? 1 : 0, bOk ? 1 : 0, tasksOk ? 1 : 0);
    return false;
  }
  bootCaptureHardFinish(bootCapHardIdx, true);
  P4CAN_SERIAL_PRINTLN("[CAN SUP] hard CAN reinitialize complete");
  return true;
}

static void canRecoverySupervisorTick(uint32_t now) {
  canBusOffPersistenceService(now);
}

// Only the supervisor changes hardware mode. The persisted mode is the
// rollback target until every controller and task has accepted the new mode.
static bool canUsbRequestedPassive = false;

static void refreshCanTxHoldAfterRecovery() {
  setCanTxAdministrativeHold(canTxAdministrativeRequested);
}

static void canUsbModeService() {
  if (!__atomic_exchange_n(&canUsbModePending, false, __ATOMIC_ACQ_REL)) return;
  const bool prior = canUsbPassive();
  bool ok = false;
  if (!canMaintenanceActive() && !canSubsystemBusy) {
    __atomic_store_n(&canUsbPassiveMode, canUsbRequestedPassive, __ATOMIC_RELEASE);
    ok = recoveryHardReinitialize(CAN_SUP_HARD_MANUAL, CAN_REC_MANUAL);
    if (ok) ok = canUsbSaveMode(canUsbRequestedPassive);
    if (!ok) {
      __atomic_store_n(&canUsbPassiveMode, prior, __ATOMIC_RELEASE);
      if (!canMaintenanceActive()) {
        // Keep the transition hold while retrying the previous hardware mode.
        __atomic_store_n(&canMaintenanceRecoveryPending, true, __ATOMIC_RELEASE);
      }
    }
  }
  if (!__atomic_load_n(&canMaintenanceRecoveryPending, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&canUsbTransitionHeld, false, __ATOMIC_RELEASE);
    refreshCanTxHoldAfterRecovery();
  }
  __atomic_store_n(&canUsbModeResult, ok, __ATOMIC_RELEASE);
  __atomic_store_n(&canUsbModeFinished, true, __ATOMIC_RELEASE);
}

static bool canUsbRequestMode(bool passive) {
  if (canMaintenanceActive() || !nativeAReady || !twaiReady || !canSupervisorHandle ||
      !canTaskNativeAHandle || !canTaskTwaiHandle) return false;
  bool idle = false;
  if (!__atomic_compare_exchange_n(&canUsbTransitionHeld, &idle, true, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
  if (passive == canUsbPassive()) {
    __atomic_store_n(&canUsbTransitionHeld, false, __ATOMIC_RELEASE);
    return true;
  }
  if (!canTxBarrierMutex || xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    __atomic_store_n(&canUsbTransitionHeld, false, __ATOMIC_RELEASE);
    return false;
  }
  canTxAdministrativeHold = true;
  xSemaphoreGive(canTxBarrierMutex);

  canUsbRequestedPassive = passive;
  __atomic_store_n(&canUsbModeFinished, false, __ATOMIC_RELEASE);
  __atomic_store_n(&canUsbModeResult, false, __ATOMIC_RELEASE);
  __atomic_store_n(&canUsbModePending, true, __ATOMIC_RELEASE);
  const uint32_t start = millis();
  while (!__atomic_load_n(&canUsbModeFinished, __ATOMIC_ACQUIRE) &&
         (uint32_t)(millis() - start) < 10000u) vTaskDelay(pdMS_TO_TICKS(10));
  return __atomic_load_n(&canUsbModeFinished, __ATOMIC_ACQUIRE) &&
         __atomic_load_n(&canUsbModeResult, __ATOMIC_ACQUIRE);
}

static void canSupervisorTask(void* arg) {
  P4CAN_SERIAL_PRINTLN("[CAN SUP] recovery-only supervisor started");
  uint32_t nextDriverRetryMs = 0;
  for (;;) {
    uint32_t now = (uint32_t)millis();
    if (canMaintenanceActive()) {
      __atomic_store_n(&canMaintenanceSupervisorParked, true, __ATOMIC_RELEASE);
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    __atomic_store_n(&canMaintenanceSupervisorParked, false, __ATOMIC_RELEASE);
    bootDiagSample();
    canUsbModeService();
    const bool restorePending = __atomic_load_n(&canMaintenanceRecoveryPending, __ATOMIC_ACQUIRE);
    if (restorePending || canTasksStopping || !canTaskNativeAHandle || !canTaskTwaiHandle) {
      if (nextDriverRetryMs == 0 || (int32_t)(now - nextDriverRetryMs) >= 0) {
        const bool restored = recoveryHardReinitialize(CAN_SUP_HARD_MANUAL, CAN_REC_MANUAL);
        nextDriverRetryMs = (uint32_t)millis() + RECOVERY_HARD_COOLDOWN_MS;
        if (restored && !canMaintenanceActive()) {
          __atomic_store_n(&canMaintenanceRecoveryPending, false, __ATOMIC_RELEASE);
          __atomic_store_n(&canUsbTransitionHeld, false, __ATOMIC_RELEASE);
          refreshCanTxHoldAfterRecovery();
        }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    nextDriverRetryMs = 0;
    if (__atomic_load_n(&canUsbTransitionHeld, __ATOMIC_ACQUIRE)) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    canRecoverySupervisorTick(now);

    // BUS-OFF persistence performs synchronous NVS write/read-back work.
    // Re-sample time afterwards, then use half-range age handling so a
    // concurrently published heartbeat can never look almost 2^32 ms old.
    now = (uint32_t)millis();

    if (!canSubsystemBusy) {
      // Independent task heartbeat: still advances while the vehicle is asleep.
      // Therefore silence on the CAN wires is not confused with a wedged task.
      bool graceDone = (uint32_t)(now - canInitTime) >= RECOVERY_TASK_START_GRACE_MS;
      bool aTaskDead = canTaskNativeAHandle && graceDone &&
                       canTaskHeartbeatTimedOutPure(
                           now, canTaskNativeAHeartbeatMs,
                           RECOVERY_TASK_HEARTBEAT_TIMEOUT_MS);
      bool bTaskDead = canTaskTwaiHandle && graceDone &&
                       canTaskHeartbeatTimedOutPure(
                           now, canTaskTwaiHeartbeatMs,
                           RECOVERY_TASK_HEARTBEAT_TIMEOUT_MS);
      if (aTaskDead || bTaskDead) {
        P4CAN_SERIAL_PRINTF("[CAN SUP] task heartbeat stale A=%u B=%u\n", aTaskDead ? 1 : 0, bTaskDead ? 1 : 0);
        recordCanTaskHeartbeatTimeout(now, aTaskDead, bTaskDead);
        requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_TASK_HEARTBEAT_TIMEOUT);
      }

      bool aFresh = recoveryFresh(now, lastCanAFrameMs, RECOVERY_BUS_FRESH_MS);
      bool bFresh = recoveryFresh(now, lastCanBFrameMs, RECOVERY_BUS_FRESH_MS);
      bool extraFresh = recoveryFresh(now, p4CanLastRxMs[p4CanBusExtra()], RECOVERY_BUS_FRESH_MS);
      bool bothFresh = aFresh && bFresh && extraFresh;
      bool anyFresh = aFresh || bFresh || extraFresh;

      if (canUsbPassive()) {
        // A single connected bus or sleeping vehicle is normal in survey mode.
        recoveryOneBusStaleStartMs = 0;
        recoveryWakeAcquireStartMs = 0;
      } else if (bothFresh) {
        if (!recoveryEverBothActive || recoverySleeping || recoveryWakeAcquireStartMs != 0) {
          P4CAN_SERIAL_PRINTLN("[CAN SUP] BODY+CHASSIS+PARTY active");
        }
        recoveryEverBothActive = true;
        recoverySleeping = false;
        recoveryWakeAcquireStartMs = 0;
        recoveryOneBusStaleStartMs = 0;
        recoveryLastBothActiveMs = now;
        recoveryColdRetryCount = 0;
        recoveryColdRetriesExhausted = false;
        recoveryOneBusStaleRetryCount = 0;
      } else if (recoveryEverBothActive) {
        // Once a real active session has been observed, all three buses going quiet
        // together is treated as normal Tesla sleep, never as a CAN failure.
        if (!anyFresh) {
          recoveryOneBusStaleStartMs = 0;
          // 三路同时静默 = 车辆休眠，不是单路故障，重置单路重装预算。
          recoveryOneBusStaleRetryCount = 0;
          if (!recoverySleeping && recoveryLastBothActiveMs != 0 &&
              (uint32_t)(now - recoveryLastBothActiveMs) >= RECOVERY_SLEEP_QUIET_MS) {
            recoverySleeping = true;
            recoveryWakeAcquireStartMs = 0;
            canRecoverySleepCount++;
            P4CAN_SERIAL_PRINTF("[CAN SUP] vehicle CAN sleep #%lu -> passive wait\n",
                          (unsigned long)canRecoverySleepCount);
          }
        } else {
          if (recoverySleeping) {
            recoverySleeping = false;
            recoveryWakeAcquireStartMs = now;
            recoveryOneBusStaleRetryCount = 0;
            canRecoveryWakeCount++;
            P4CAN_SERIAL_PRINTF("[CAN SUP] vehicle CAN wake #%lu -> acquire other bus\n",
                          (unsigned long)canRecoveryWakeCount);
          }

          if (recoveryWakeAcquireStartMs == 0) {
            if (recoveryOneBusStaleStartMs == 0) recoveryOneBusStaleStartMs = now;
            if ((uint32_t)(now - recoveryOneBusStaleStartMs) >= RECOVERY_ONE_BUS_STALE_MS &&
                (recoveryLastHardRequestMs == 0 ||
                 (uint32_t)(now - recoveryLastHardRequestMs) >= RECOVERY_HARD_COOLDOWN_MS)) {
              // P0-2: 有界重装。单路长期无数据（例如某条总线本就间歇发送，
              // 或物理层已断）时，最多重装 RECOVERY_ONE_BUS_STALE_MAX_RETRIES
              // 次；预算耗尽后进入被动等待，不再每 10 s 卸载重装另外两路正常
              // CAN。三路重新同时活跃或车辆休眠唤醒时预算归零。
              if (recoveryOneBusStaleRetryCount < RECOVERY_ONE_BUS_STALE_MAX_RETRIES) {
                recoveryOneBusStaleRetryCount++;
                recoveryLastHardRequestMs = now;
                recoveryOneBusStaleStartMs = 0;
                P4CAN_SERIAL_PRINTF("[CAN SUP] one-bus stale hard retry %u/%u\n",
                              (unsigned)recoveryOneBusStaleRetryCount,
                              (unsigned)RECOVERY_ONE_BUS_STALE_MAX_RETRIES);
                requestCanSubsystemRestart(CAN_SUP_HARD_STALE, CAN_REC_ONE_BUS_STALE);
              } else {
                recoveryOneBusStaleStartMs = 0;
                recoverySleeping = true;
                P4CAN_SERIAL_PRINTLN("[CAN SUP] one-bus stale retries exhausted -> passive wait");
              }
            }
          }
        }

        if (!recoverySleeping && recoveryWakeAcquireStartMs != 0 &&
            (uint32_t)(now - recoveryWakeAcquireStartMs) >= RECOVERY_WAKE_ACQUIRE_MS &&
            (recoveryLastHardRequestMs == 0 ||
             (uint32_t)(now - recoveryLastHardRequestMs) >= RECOVERY_HARD_COOLDOWN_MS)) {
          recoveryLastHardRequestMs = now;
          recoveryWakeAcquireStartMs = now;
          requestCanSubsystemRestart(CAN_SUP_HARD_ACQUIRE, CAN_REC_WAKE_ACQUIRE_TIMEOUT);
        }
      } else {
        // Cold boot / P4-CAN reset before a full A+B acquisition.
        // Retry hard initialization only a bounded number of times. If the
        // vehicle is simply asleep, stop tearing controllers down and wait for
        // a real CAN frame to wake the acquisition path.
        if (anyFresh && recoveryWakeAcquireStartMs == 0) recoveryWakeAcquireStartMs = now;

        uint32_t sinceInit = (uint32_t)(now - canInitTime);
        bool acquisitionTimedOut = (recoveryWakeAcquireStartMs != 0)
          ? ((uint32_t)(now - recoveryWakeAcquireStartMs) >= RECOVERY_COLD_FIRST_ACQUIRE_MS)
          : (sinceInit >= RECOVERY_COLD_FIRST_ACQUIRE_MS);

        uint32_t interval = (recoveryColdRetryCount == 0)
          ? RECOVERY_COLD_FIRST_ACQUIRE_MS : RECOVERY_COLD_RETRY_INTERVAL_MS;
        bool intervalPassed = (recoveryLastHardRequestMs == 0) ||
                              ((uint32_t)(now - recoveryLastHardRequestMs) >= interval);

        if (acquisitionTimedOut && intervalPassed &&
            recoveryColdRetryCount < RECOVERY_COLD_MAX_RETRIES) {
          recoveryColdRetryCount++;
          recoveryLastHardRequestMs = now;
          recoveryWakeAcquireStartMs = 0;
          P4CAN_SERIAL_PRINTF("[CAN SUP] cold acquire retry %u/%u\n",
                        (unsigned)recoveryColdRetryCount,
                        (unsigned)RECOVERY_COLD_MAX_RETRIES);
          requestCanSubsystemRestart(CAN_SUP_HARD_ACQUIRE, CAN_REC_COLD_ACQUIRE_TIMEOUT);
        } else if (recoveryColdRetryCount >= RECOVERY_COLD_MAX_RETRIES &&
                   !recoveryColdRetriesExhausted) {
          recoveryColdRetriesExhausted = true;
          recoverySleeping = true;
          P4CAN_SERIAL_PRINTLN("[CAN SUP] no RX after bounded retries -> passive sleep/wake wait");
        }

        // If a real frame arrives after passive wait, resume bounded acquisition.
        if (recoveryColdRetriesExhausted && anyFresh) {
          recoveryColdRetriesExhausted = false;
          recoverySleeping = false;
          recoveryColdRetryCount = 0;
          recoveryWakeAcquireStartMs = now;
        }
      }
    }

    uint8_t cmd = CAN_SUP_NONE;
    uint8_t diagReason = CAN_REC_NONE;
    portENTER_CRITICAL(&canRecoveryMux);
    cmd = canSupervisorCommand;
    diagReason = canPendingHardDiagReason;
    canSupervisorCommand = CAN_SUP_NONE;
    canPendingHardDiagReason = CAN_REC_NONE;
    portEXIT_CRITICAL(&canRecoveryMux);

    if (cmd != CAN_SUP_NONE && !canSubsystemBusy) {
      if (!recoveryHardReinitialize(cmd, diagReason)) {
        // 运行时硬恢复失败不再整机重启（P 档随机重启路径之一）：
        // 硬恢复本身已经反复重装过两个控制器，再重启整机既修不好物理层，
        // 又会让车辆在 P 档/行驶中突然黑屏重启。这里进入被动等待——
        // supervisor 的 cold-retry / sleep-wake 逻辑会在后续帧到达时继续恢复，
        // 有界且冷却，Web 全程保活，用户仍可进页面查看诊断。
        recoverySleeping = true;
        recoveryWakeAcquireStartMs = 0;
        recoveryOneBusStaleStartMs = 0;
        P4CAN_SERIAL_PRINTLN("[CAN SUP] hard recovery failed -> passive wait (no reboot)");
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// 上电启动 CAN 子系统（恢复窗口 + 两个 RX 任务 + 自动换挡任务 + 监督任务）。
// 失败时按预算决定「重启」还是「降级」。返回 false 表示已进入降级模式：
// 调用方应跳过后续所有 CAN 相关启动，直接去起网络/Web。
static bool canBootStartSubsystems() {
  canTwaiResetErrorAlertWindow();
  canInitTime = millis();
  bootCaptureMarkOnce(&bootCapCanInitDoneMs);
  if (!recoveryStartCanTasks()) restartP4CanSafely();
  if (canBootDegradedMode) return false;
  if (xTaskCreatePinnedToCore(gearShiftTask, "autoShift", 12288, nullptr, 2, &gearShiftTaskHandle, 0) != pdPASS)
    restartP4CanSafely();
  if (canBootDegradedMode) return false;
  bootCaptureMarkOnce(&bootCapCanTasksStartedMs);

  BaseType_t retSup = xTaskCreatePinnedToCore(canSupervisorTask, "canSup", 6144, nullptr, 3, &canSupervisorHandle, 0);
  if (retSup != pdPASS) {
    P4CAN_SERIAL_PRINTF("CAN supervisor task creation failed: %d\n", retSup);
    restartP4CanSafely();
  }
  return !canBootDegradedMode;
}

// ═══════════════════════════════════════════════════════════════
// SETUP / LOOP
// ═══════════════════════════════════════════════════════════════
