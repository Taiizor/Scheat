// Copyright (c) 2026 Taiizor. MIT License.
using System;

namespace Scheat;

/// <summary>Reasons why an operation failed. The numbers are those of the C library.</summary>
public enum ScheatErrorCode
{
    /// <summary>No error.</summary>
    None = 0,
    /// <summary>There is not enough memory, or a result does not fit into an array.</summary>
    OutOfMemory = 2,
    /// <summary>The data is not in Scheat format.</summary>
    Format = 4,
    /// <summary>The data was written by a newer, incompatible version.</summary>
    Version = 5,
    /// <summary>The data is damaged.</summary>
    Corrupt = 6,
    /// <summary>The data was decoded, but the checksum does not match: it is damaged.</summary>
    Checksum = 7,
    /// <summary>The data ends inside a frame.</summary>
    Truncated = 8,
    /// <summary>A limit in <see cref="ScheatDecompressOptions"/> was exceeded.</summary>
    Limit = 9,
}

/// <summary>The exception that is thrown when data cannot be decompressed (or, if memory runs out, compressed).</summary>
public class ScheatException : Exception
{
    /// <summary>Creates an exception with the default message of an error code.</summary>
    /// <param name="errorCode">The reason.</param>
    public ScheatException(ScheatErrorCode errorCode) : this(errorCode, null) { }

    /// <summary>Creates an exception with the default message of an error code.</summary>
    /// <param name="errorCode">The reason.</param>
    /// <param name="innerException">The exception that caused this one, if any.</param>
    public ScheatException(ScheatErrorCode errorCode, Exception? innerException) : base(Text(errorCode), innerException) => ErrorCode = errorCode;

    /// <summary>The reason.</summary>
    public ScheatErrorCode ErrorCode { get; }

    private static string Text(ScheatErrorCode code) => code switch
    {
        ScheatErrorCode.OutOfMemory => "Out of memory.",
        ScheatErrorCode.Format => "The data is not in Scheat format.",
        ScheatErrorCode.Version => "The data was written by a newer version of Scheat.",
        ScheatErrorCode.Corrupt => "The data is damaged.",
        ScheatErrorCode.Checksum => "Checksum mismatch: the data is damaged.",
        ScheatErrorCode.Truncated => "Unexpected end of data.",
        ScheatErrorCode.Limit => "A configured limit was exceeded.",
        _ => "Unknown error.",
    };
}
