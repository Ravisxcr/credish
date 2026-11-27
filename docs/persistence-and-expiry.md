# Persistence and Expiry

## Persistence Modes

Credish supports four persistence modes:

| Mode | Description |
| --- | --- |
| `PERSISTENCE.NONE` | Pure in-memory mode. Data is discarded when the client closes. |
| `PERSISTENCE.RDB` | Binary snapshot mode. Use `save()` or `bgsave()` to write snapshots. |
| `PERSISTENCE.AOF` | Append-only file mode. Mutating commands are logged and replayed. |
| `PERSISTENCE.HYBRID` | Combines snapshot and append-only persistence. This is the default. |

Persistence files are created under `data_dir`: a binary snapshot at
`credish.rdb` (used by `rdb`/`hybrid`) and an append-only command log at
`credish.aof` (used by `aof`/`hybrid`).

`save_interval` (default `300` seconds, passed to the `CredishClient`
constructor) controls automatic periodic RDB snapshots driven by the background
sweep thread when running in `rdb` or `hybrid` mode. Setting `save_interval=0`
disables periodic background saves (leaving explicit `save()`/`bgsave()` calls
and the final RDB snapshot on `close()`).

### Hybrid Mode Behavior

`hybrid` mode loads the `credish.rdb` base snapshot first (when present) and
then replays `credish.aof` deltas on startup. Writes continue to append to
`credish.aof`, while periodic/manual `save()`/`bgsave()` calls and `close()`
refresh `credish.rdb`.

## RDB Example

```python
from pathlib import Path
from credish import CredishClient, PERSISTENCE

data_dir = Path("./credish-data")
data_dir.mkdir(exist_ok=True)

with CredishClient(data_dir=str(data_dir), persistence=PERSISTENCE.RDB) as client:
    client.set("rdb_key", "hello")
    client.save()

with CredishClient(data_dir=str(data_dir), persistence=PERSISTENCE.RDB) as client:
    assert client.get("rdb_key") == b"hello"
```

## AOF Example

```python
from credish import CredishClient, PERSISTENCE

with CredishClient(data_dir="./credish-data", persistence=PERSISTENCE.AOF) as client:
    client.set("aof_key", "world")

with CredishClient(data_dir="./credish-data", persistence=PERSISTENCE.AOF) as client:
    assert client.get("aof_key") == b"world"
```

### AOF fsync Modes

`aof_fsync` (default `AOF_FSYNC.EVERYSEC`) controls how aggressively AOF
writes are flushed to disk:

| Mode | Behavior |
| --- | --- |
| `AOF_FSYNC.ALWAYS` | Flush after every appended command. Safest, slowest. |
| `AOF_FSYNC.EVERYSEC` | Flushed roughly once per second in the background by `aof_fsync_bg()`. |
| `AOF_FSYNC.NO` | Let the OS decide when to flush. |

```python
from credish import CredishClient, PERSISTENCE, AOF_FSYNC

with CredishClient(persistence=PERSISTENCE.AOF, aof_fsync=AOF_FSYNC.ALWAYS) as client:
    client.set("critical", "value")
```

Calling `close()` flushes and closes the AOF file handle cleanly.

### What the AOF Logs

Mutating commands across strings (`SET` including `FMT` type metadata and
absolute expiry deadlines, `INCRBY`), lists (`LPUSH`, `RPUSH`), hashes
(`HSET`, `HDEL`), sorted sets (`ZADD`, `ZREM`), key/expiry commands (`DEL`,
`EXPIRE`, `PEXPIRE`, `PERSIST`), and store/database operations (`SELECT`,
`FLUSHDB`) are appended to `credish.aof` and replayed on startup. If a crash
leaves a truncated or corrupted partial record at the end of `credish.aof`,
startup replays all complete records up to that point and truncates the corrupt
tail.

## Expiry and TTL

Expiry can be attached at write time with `set(..., ex=...)` or
`set(..., px=...)`, or after a key exists using `expire()` and `pexpire()`.

```python
client.set("token", "abc", ex=60)
client.ttl("token")

client.pexpire("token", 500)
client.pttl("token")
```

Use `persist()` to remove expiry:

```python
client.persist("token")
assert client.ttl("token") == -1
```

TTL sentinel values:

- `>= 0`: remaining lifetime
- `-1`: key exists but has no expiry
- `-2`: key does not exist

Expired keys are treated as missing. Reads perform lazy expiry checks (an
expired key is deleted the moment it's looked up), and a background thread
also actively sweeps each database roughly every 100 ms, sampling expired
keys and deleting them even if they're never read again. See
[Internals: Expiry](internals.md#expiry) for the sampling algorithm.

RDB persists each key's TTL as an absolute millisecond deadline in the
snapshot. AOF does not currently persist TTLs at all — see
[What the AOF Actually Logs](#what-the-aof-actually-logs) above.
