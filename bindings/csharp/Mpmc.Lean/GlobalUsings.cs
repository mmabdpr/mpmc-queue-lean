// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

// Equivalent to MSBuild's <ImplicitUsings>enable</ImplicitUsings> for
// Microsoft.NET.Sdk.  rules_dotnet 0.23 predates per-target implicit usings.
// SDK defaults that the library does not use are omitted so IDE0005 stays clean.
global using System;
global using System.Collections.Generic;
global using System.IO;
global using System.Threading;
