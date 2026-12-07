// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Reflection;
using System.Runtime.InteropServices;

#if MPMC_CSHARP_TESTING
using System.Runtime.CompilerServices;
#endif

[assembly: AssemblyMetadata("IsTrimmable", "True")]
[assembly: AssemblyMetadata("IsAotCompatible", "True")]
// CA5392: pin the runtime's fallback probe order for the P/Invokes in this
// assembly.  NativeLibraryLoader installs a DllImport resolver that loads the
// library from an absolute path before this fallback applies; when it cannot
// resolve, restricting the default probe to safe directories keeps the
// process from searching the working directory.
[assembly: DefaultDllImportSearchPaths(DllImportSearchPath.SafeDirectories)]

#if MPMC_CSHARP_TESTING
[assembly: InternalsVisibleTo("Mpmc.Lean.Tests")]
#endif
