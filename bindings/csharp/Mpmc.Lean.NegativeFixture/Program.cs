// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// This project is intentionally not part of the solution.  The negative-case
// script builds it once per case and requires the matching compiler diagnostic.
#if MPMC_NEGATIVE_SPAN
using System;

static class Program
{
    private static ReadOnlySpan<byte> Escape(scoped ReadOnlySpan<byte> payload)
    {
        return payload;
    }

    private static void Main()
    {
        _ = nameof(Escape);
    }
}
#elif MPMC_NEGATIVE_BORROW_RETURN
using Mpmc.Lean;

static class Program
{
    private static ShmBorrow EscapeBorrow(scoped ShmBorrow payload) => payload;

    private static void Main()
    {
        _ = nameof(EscapeBorrow);
    }
}
#elif MPMC_NEGATIVE_BORROW_CAPTURE
using System;
using Mpmc.Lean;

static class Program
{
    private static void CaptureBorrow(scoped ShmBorrow payload)
    {
        Func<int> capture = () => payload.Size;
        _ = capture;
    }

    private static void Main()
    {
        _ = nameof(CaptureBorrow);
    }
}
#else
// Positive control: the fixture compiles cleanly without a negative define,
// proving the diagnostics below come from the case under test.
static class Program
{
    private static void Main()
    {
    }
}
#endif
