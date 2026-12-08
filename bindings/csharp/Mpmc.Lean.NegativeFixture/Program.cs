// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// This project is intentionally not part of the solution.  The negative-case
// script builds it once per case and requires the matching compiler diagnostic.
// Every branch uses top-level statements so the fixture also satisfies the
// binding tree's IDE analyzers while the compiler error stays in the region
// the negative-case script asserts on.
#if MPMC_NEGATIVE_SPAN
using System;

static ReadOnlySpan<byte> Escape(scoped ReadOnlySpan<byte> payload)
{
    return payload;
}

_ = nameof(Escape);
#elif MPMC_NEGATIVE_BORROW_RETURN
using Mpmc.Lean;

static ShmBorrow EscapeBorrow(scoped ShmBorrow payload)
{
    return payload;
}

_ = nameof(EscapeBorrow);
#elif MPMC_NEGATIVE_BORROW_CAPTURE
using System;
using Mpmc.Lean;

void CaptureBorrow(scoped ShmBorrow payload)
{
    int Capture()
    {
        return payload.Size;
    }
    Func<int> capture = Capture;
    _ = capture;
}

_ = nameof(CaptureBorrow);
#else
// Positive control: the fixture compiles cleanly without a negative define,
// proving the diagnostics below come from the case under test.
return;
#endif
