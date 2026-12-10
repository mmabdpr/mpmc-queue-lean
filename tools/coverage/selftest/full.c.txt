/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Fully covered control fixture.  Every line and both branches of classify
 * execute, so the runner selftest must accept the 100% thresholds.
 */
int classify(int value) {
  if (value > 0) {
    return 1;
  }
  return 2;
}

int main(void) { return (classify(1) - 1) + (classify(-1) - 2); }
