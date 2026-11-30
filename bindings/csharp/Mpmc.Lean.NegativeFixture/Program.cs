// This project is intentionally not part of the solution.  It must fail to
// compile: a scoped span parameter cannot be returned.  This pins the
// compiler diagnostic that the callback's `scoped` annotation relies on.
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
