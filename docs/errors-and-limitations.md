# Errors and Limitations

## Exceptions

Credish exports these exception classes:

```python
from credish import CredishError, ResponseError, DataError, WrongTypeError
```

Common error behavior:

- Invalid key types raise `TypeError`.
- `set()` accepts `bytes`, `str`, `bool`, `int`, `float`, `bytearray`,
  `memoryview`, `None`, and JSON-compatible `list`/`dict` values. `bool`,
  `None`, `list`, and `dict` are stored as JSON; non-string `dict` keys inside
  such a value raise `DataError`. Any other type (e.g. a tuple or an
  arbitrary object) raises `DataError`, not `TypeError`.
- Wrong-type operations raise a plain `TypeError` containing `"WRONGTYPE"` in
  the current C extension. The `WrongTypeError` exception class is exported
  from `credish` but is not currently raised by any operation — it is reserved
  for a future error-type pass.
- `set(..., nx=True, xx=True)` raises `DataError`.
- `set(..., ex=..., px=...)` raises `DataError`, and non-positive `ex`/`px`
  values (`<= 0`) raise `DataError`.
- `select()` and the `db=` constructor argument raise `DataError` for a
  non-integer database index and `ValueError` for an integer outside `0..15`.
- `incrby()` and `hincrby()` raise `TypeError` if `amount` is not an integer,
  `ValueError` if the currently stored value is not a base-10 integer, and
  `OverflowError` on signed 64-bit integer overflow.
- Operations on a closed `CredishClient` (and any `session()` sharing it) raise
  `ValueError`.

## Unimplemented Methods

Some `CredishClient` methods are present in Python as part of the planned
Redis-compatible API, but raise `NotImplementedError` when called:

Unimplemented string methods:

```text
getset, mset, mget, append, strlen
```

Unimplemented list methods:

```text
lpop, rpop, lindex, lset, lrem, ltrim
```

Unimplemented key-space methods:

```text
keys
```

## Planned Set Commands

Set methods are present in the Python wrapper as part of the planned
Redis-compatible API, but they are not currently exported by the C extension.
Hash methods (`hset`, `hget`, `hmset`, `hmget`, `hdel`, `hexists`, `hgetall`,
`hkeys`, `hvals`, `hlen`, `hincrby`) are fully implemented — see
[API Reference: Hash Commands](api-reference.md#hash-commands).

Planned set methods:

```text
sadd, srem, smembers, sismember, scard, sunion, sinter, sdiff
```

## Current Limitations

- The set command group is planned and currently raises `NotImplementedError`.
- Several planned string/list/key-space methods exist in Python and raise
  `NotImplementedError` (see [Unimplemented Methods](#unimplemented-methods)).
- This is an in-process cache, not a network Redis server.
- Credish builds on Linux and macOS with a POSIX-thread-capable C compiler,
  and on Windows using native threading APIs (`SRWLOCK`, `CRITICAL_SECTION`,
  `_beginthreadex`) behind the same internal interface — see
  [Internals: Architecture](internals.md#architecture).
- The integer-optimised `intset` encoding exists in the C source but is not
  yet used by `OBJ_SET` storage or the persistence formats.
- Redis compatibility focuses on common command semantics, not complete Redis
  protocol or server behavior.
