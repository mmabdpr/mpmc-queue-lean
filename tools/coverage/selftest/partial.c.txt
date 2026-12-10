/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Deliberately incomplete coverage fixture.  The else-branch and its return
 * line are executable but never reached, so the runner selftest must reject
 * the report at a 100% line or branch threshold.
 */
int classify(int value) {
  if (value > 0) {
    return 1;
  }
  return 2;
}

int main(void) { return classify(1) == 1 ? 0 : 1; }
