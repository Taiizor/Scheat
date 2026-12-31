// A minimal parallel-for on dedicated threads (thread.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.ExceptionServices;
using System.Threading;

namespace Scheat;

internal static class Pool
{
    public const int MAX_THREADS = 64;

    /// <summary>Runs fn(i) for i in [0, count) on up to e.Threads threads, this one included. Every call may fail on
    /// its own; when all are done, the failure of the first one is reported.</summary>
    public static void Parallel(Env e, int count, Action<int> fn)
    {
        Exception?[] errors = new Exception?[count];
        int next = -1;
        void Work()
        {
            for (int i; (i = Interlocked.Increment(ref next)) < count;)
            {
                try
                {
                    e.Cancel.ThrowIfCancellationRequested();
                    fn(i);
                }
                catch (Exception x)
                {
                    errors[i] = x;
                }
            }
        }
        Thread[] th = new Thread[Math.Max(Math.Min(Math.Min(e.Threads, MAX_THREADS), count) - 1, 0)];
        int n = 0;
        try
        {
            for (; n < th.Length; n++)
            {
                Thread t = new(Work, 1 << 20) { IsBackground = true, Name = "Scheat" };
                t.Start();
                th[n] = t;
            }
        }
        catch (Exception x) when (x is OutOfMemoryException or ThreadStartException or PlatformNotSupportedException)
        {
            /* fewer threads than asked for is fine */
        }
        Work();
        for (int i = 0; i < n; i++) th[i].Join();
        foreach (Exception? x in errors) if (x != null) ExceptionDispatchInfo.Throw(x);
    }
}
