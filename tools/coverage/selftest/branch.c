/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Branch-only coverage fixture.  Every line executes, but the short-circuit
 * operand is never evaluated for a zero value, so a branch threshold must fail
 * even though the line threshold passes.
 */
int nonzero(int value) { return value != 0 && value > -1; }

int main(void) { return nonzero(1) == 1 ? 0 : 1; }
