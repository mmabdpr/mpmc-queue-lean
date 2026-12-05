// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Runtime.InteropServices;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies that the managed interop surface matches the native ABI and stays pointer-free.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class NativeContractTests
{
    // The interop structs are internal and visible only through the
    // MPMC_CSHARP_TESTING InternalsVisibleTo.  Keep them fully qualified:
    // dotnet format loads this reference without that property and would flag
    // the namespace using as unnecessary.
    /// <summary>Verifies interop layouts match the native ABI.</summary>
    [Test]
    public void InteropLayoutsMatchTheNativeAbi()
    {
        Assert.AreEqual(24, Marshal.SizeOf<Interop.ShmConfig>());
        Assert.AreEqual(16, Marshal.SizeOf<Interop.ShmTicket>());
        Assert.AreEqual(32, Marshal.SizeOf<Interop.ShmMessage>());
        Assert.AreEqual(16, Marshal.SizeOf<Interop.ShmNonce>());
    }

    /// <summary>Verifies callback span parameters are scoped.</summary>
    [Test]
    public void CallbackSpanParametersAreScoped()
    {
        AssertScoped(
            typeof(ShmSpanWriter<int>).GetMethod("Invoke")!.GetParameters()[1]);
        AssertScoped(
            typeof(ShmBufferWriter<int>).GetMethod("Invoke")!.GetParameters()[1]);
        AssertScoped(
            typeof(ShmMessageReader<int>).GetMethod("Invoke")!.GetParameters()[1]);
        AssertScoped(
            typeof(ShmDispositionReader<int>).GetMethod("Invoke")!.GetParameters()[1]);
    }

    private static void AssertScoped(ParameterInfo parameter)
    {
        Assert.That(
            parameter.GetCustomAttributesData().Any(
                static attribute =>
                    attribute.AttributeType.FullName ==
                    "System.Runtime.CompilerServices.ScopedRefAttribute"),
            Is.True);
    }

    /// <summary>Verifies ABI fingerprint is valid and backend is single-bit.</summary>
    [Test]
    public void AbiFingerprintIsValidAndBackendIsSingleBit()
    {
        uint kernel = ShmNative.KernelAbi;
        Assert.AreEqual(1u, kernel >> 28);
        Assert.True(ShmNative.KernelAbi64 != 0);
        ulong atomic = ShmNative.AtomicAbi;
        Assert.AreNotEqual(0UL, atomic);
        Assert.AreEqual(0UL, atomic & (atomic - 1));
        ulong? expected = ExpectedAtomicAbi();
        if (expected is not null)
        {
            Assert.AreEqual(expected.Value, atomic);
        }

        ShmAtomicBackend backend = ShmChannel.AtomicBackend;
        Assert.AreNotEqual(ShmAtomicBackend.Unavailable, backend);
        Assert.True(Enum.IsDefined(backend));
    }

    private static ulong? ExpectedAtomicAbi()
    {
        string? configured = Environment.GetEnvironmentVariable("MPMC_EXPECT_ATOMIC_ABI");
        if (!string.IsNullOrEmpty(configured))
        {
            Assert.True(ulong.TryParse(configured, out ulong explicitValue),
                "MPMC_EXPECT_ATOMIC_ABI must be a decimal integer");
            return explicitValue;
        }

        if (OperatingSystem.IsLinux() &&
            RuntimeInformation.ProcessArchitecture == Architecture.X64)
        {
            return 1UL << 1;
        }
        if (OperatingSystem.IsMacOS())
        {
            return 1UL << 2;
        }
        if (OperatingSystem.IsLinux() &&
            RuntimeInformation.ProcessArchitecture == Architecture.Arm64)
        {
            // Bazel's default Linux arm64 target is baseline; the LSE CI row
            // sets MPMC_EXPECT_ATOMIC_ABI explicitly.
            return 1UL << 3;
        }
        return null;
    }

    /// <summary>Verifies public API has no unsafe pointer or nint surface.</summary>
    [Test]
    public void PublicApiHasNoUnsafePointerOrNintSurface()
    {
        Assembly assembly = typeof(MpmcQueue).Assembly;
        foreach (Type type in assembly.GetExportedTypes())
        {
            AssertSafeSurface(type);
            foreach (MemberInfo member in type.GetMembers(
                BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static |
                BindingFlags.DeclaredOnly))
            {
                Assert.False(member.Name.Contains("Unsafe", StringComparison.Ordinal));
                if (typeof(Delegate).IsAssignableFrom(type) && member is ConstructorInfo)
                {
                    continue;
                }
                try
                {
                    switch (member)
                    {
                        case MethodInfo method:
                            AssertSafeSurface(method.ReturnType);
                            AssertSafeParameters(method.GetParameters());
                            if (method.IsGenericMethodDefinition)
                            {
                                foreach (Type argument in method.GetGenericArguments())
                                {
                                    AssertSafeSurface(argument);
                                }
                            }
                            break;
                        case ConstructorInfo constructor:
                            AssertSafeParameters(constructor.GetParameters());
                            break;
                        case PropertyInfo property:
                            AssertSafeSurface(property.PropertyType);
                            AssertSafeParameters(property.GetIndexParameters());
                            break;
                        case FieldInfo field:
                            AssertSafeSurface(field.FieldType);
                            break;
                        case EventInfo @event:
                            AssertSafeSurface(@event.EventHandlerType!);
                            break;
                        default:
                            break;
                    }
                }
                catch (AssertionException error)
                {
                    throw new AssertionException($"{type.FullName}.{member.Name}: {error.Message}");
                }
            }
        }
    }

    private static void AssertSafeParameters(ParameterInfo[] parameters)
    {
        foreach (ParameterInfo parameter in parameters)
        {
            AssertSafeSurface(parameter.ParameterType);
        }
    }

    private static void AssertSafeSurface(Type type)
    {
        if (type.IsByRef || type.IsArray)
        {
            AssertSafeSurface(type.GetElementType()!);
            return;
        }
        if (type.IsGenericParameter)
        {
            foreach (Type constraint in type.GetGenericParameterConstraints())
            {
                AssertSafeSurface(constraint);
            }
            return;
        }
        if (type.IsGenericType)
        {
            foreach (Type argument in type.GetGenericArguments())
            {
                AssertSafeSurface(argument);
            }
        }

        Assert.False(type.IsPointer, $"pointer type leaked: {type}");
        Assert.False(type.IsFunctionPointer, $"function pointer leaked: {type}");
        Assert.AreNotEqual(typeof(IntPtr), type);
        Assert.AreNotEqual(typeof(UIntPtr), type);
    }

}
