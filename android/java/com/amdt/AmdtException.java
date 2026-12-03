package com.amdt;

import java.io.IOException;

/** Thrown for damaged, truncated or otherwise invalid AMDT data, and for misuse. {@link #code} is an AMDT_ERR_* value. */
public class AmdtException extends IOException {
    private static final long serialVersionUID = 1L;
    public static final int ARG = 1, SMALL = 2, CORRUPT = 3, INTERNAL = 4, STATE = 5;
    public final int code;
    public AmdtException(int code, String message) { super(message); this.code = code; }
}
