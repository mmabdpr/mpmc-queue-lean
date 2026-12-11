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
        // Act
        int configSize = Marshal.SizeOf<Interop.ShmConfig>();
        int ticketSize = Marshal.SizeOf<Interop.ShmTicket>();
        int messageSize = Marshal.SizeOf<Interop.ShmMessage>();
        int nonceSize = Marshal.SizeOf<Interop.ShmNonce>();

        // Assert
        Assert.AreEqual(24, configSize);
        Assert.AreEqual(16, ticketSize);
        Assert.AreEqual(32, messageSize);
        Assert.AreEqual(16, nonceSize);
    }

    /// <summary>Verifies callback span parameters are scoped.</summary>
    [Test]
    public void CallbackSpanParametersAreScoped()
    {
        // Arrange
        ParameterInfo[] parameters =
        [
            typeof(ShmSpanWriter<int>).GetMethod("Invoke")!.GetParameters()[1],
            typeof(ShmBufferWriter<int>).GetMethod("Invoke")!.GetParameters()[1],
            typeof(ShmMessageReader<int>).GetMethod("Invoke")!.GetParameters()[1],
            typeof(ShmDispositionReader<int>).GetMethod("Invoke")!.GetParameters()[1],
        ];

        // Assert
        AssertScoped(parameters[0]);
        AssertScoped(parameters[1]);
        AssertScoped(parameters[2]);
        AssertScoped(parameters[3]);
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
        // Act
        ulong? expected = ExpectedAtomicAbi();
        uint kernel = ShmNative.KernelAbi;
        ulong kernel64 = ShmNative.KernelAbi64;
        ulong atomic = ShmNative.AtomicAbi;
        ShmAtomicBackend backend = ShmChannel.AtomicBackend;

        // Assert
        Assert.AreEqual(1u, kernel >> 28);
        Assert.True(kernel64 != 0);
        Assert.AreNotEqual(0UL, atomic);
        Assert.AreEqual(0UL, atomic & (atomic - 1));
        if (expected is not null)
        {
            Assert.AreEqual(expected.Value, atomic);
        }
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
        // Arrange
        Assembly assembly = typeof(MpmcQueue).Assembly;

        // Act
        List<(Type Type, MemberInfo[] Members)> surface = [];
        foreach (Type type in assembly.GetExportedTypes())
        {
            MemberInfo[] members = type.GetMembers(
                BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static |
                BindingFlags.DeclaredOnly);
            surface.Add((type, members));
        }

        // Assert
        foreach ((Type type, MemberInfo[] members) in surface)
        {
            AssertSafeSurface(type);
            foreach (MemberInfo member in members)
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
