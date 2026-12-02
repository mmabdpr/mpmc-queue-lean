// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Reflection;

#if MPMC_CSHARP_TESTING
using System.Runtime.CompilerServices;
#endif

[assembly: AssemblyMetadata("IsTrimmable", "True")]
[assembly: AssemblyMetadata("IsAotCompatible", "True")]

#if MPMC_CSHARP_TESTING
[assembly: InternalsVisibleTo("Mpmc.Lean.Tests")]
#endif
