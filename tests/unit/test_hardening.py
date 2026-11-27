import threading
import time

import pytest
from credish import CredishClient, DataError, PERSISTENCE


def test_aof_persists_del_expire_persist_flushdb_and_multidb(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="aof", aof_fsync="always") as c:
        db1 = c.session(db=1)

        c.set("keep", "val")
        c.set("deleted", "gone")
        c.delete("deleted")

        c.set("short", "bye", px=20)
        c.set("persisted", "stay", ex=1)
        c.persist("persisted")

        db1.set("other_db", "v1")
        time.sleep(0.04)

    with CredishClient(data_dir=str(tmp_path), persistence="aof") as c:
        db1 = c.session(db=1)
        assert c.get("keep") == b"val"
        assert c.get("deleted") is None
        assert c.get("short") is None
        assert c.get("persisted") == b"stay"
        assert c.ttl("persisted") == -1
        assert db1.get("other_db") == b"v1"
        assert c.dbsize() == 2
        assert db1.dbsize() == 1

        c.flushdb()
        assert c.dbsize() == 0

    with CredishClient(data_dir=str(tmp_path), persistence="aof") as c:
        db1 = c.session(db=1)
        assert c.dbsize() == 0
        assert db1.get("other_db") == b"v1"


def test_hybrid_loads_rdb_base_plus_aof_delta_without_duplication(tmp_path):
    # Phase 1: write list + string and snapshot with save() (resets AOF).
    with CredishClient(data_dir=str(tmp_path), persistence=PERSISTENCE.HYBRID, aof_fsync="always") as c:
        c.rpush("items", "a")
        c.set("k", "v1")
        assert c.save() is True

        # Post-snapshot deltas written to AOF; verify reopen does NOT double-apply "a".
        c.rpush("items", "b")
        c.delete("k")
        c.incrby("counter", 5)

        # Snapshot credish.aof before close() writes final RDB & truncates AOF,
        # so we can also simulate an unclean crash (stale RDB + AOF delta).
        aof_bytes = (tmp_path / "credish.aof").read_bytes()
        rdb_bytes = (tmp_path / "credish.rdb").read_bytes()

    # Simulate crash state: restore pre-close RDB base + AOF delta.
    (tmp_path / "credish.rdb").write_bytes(rdb_bytes)
    (tmp_path / "credish.aof").write_bytes(aof_bytes)

    with CredishClient(data_dir=str(tmp_path), persistence=PERSISTENCE.HYBRID) as c:
        assert c.lrange("items", 0, -1) == [b"a", b"b"]
        assert c.get("k") is None
        assert c.get("counter") == b"5"


def test_rdb_load_rejects_corrupted_crc(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        c.set("safe", "value")
        assert c.save() is True

    rdb_path = tmp_path / "credish.rdb"
    data = bytearray(rdb_path.read_bytes())
    # Flip a byte in the payload before the trailing CRC32.
    data[-6] ^= 0xFF
    rdb_path.write_bytes(bytes(data))

    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        assert c.get("safe") is None
        assert c.dbsize() == 0


def test_concurrent_get_native_and_type_changes_never_mismatch(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        c.set("race", {"a": 1})
        errors = []
        stop = threading.Event()

        def writer():
            i = 0
            while not stop.is_set():
                if i % 3 == 0:
                    c.set("race", {"n": i})
                elif i % 3 == 1:
                    c.set("race", i)
                else:
                    c.set("race", f"str-{i}")
                i += 1

        def reader():
            while not stop.is_set():
                try:
                    val = c.get("race", native=True)
                    assert isinstance(val, (dict, int, str)) or val is None
                except Exception as exc:
                    errors.append(exc)

        wt = threading.Thread(target=writer)
        rt = threading.Thread(target=reader)
        wt.start()
        rt.start()
        time.sleep(0.15)
        stop.set()
        wt.join()
        rt.join()

        assert errors == []


def test_bgsave_and_concurrent_writes_do_not_stall_or_fail(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        for i in range(200):
            c.set(f"k:{i}", f"v:{i}")
        assert c.bgsave() is True
        for i in range(200, 400):
            c.set(f"k:{i}", f"v:{i}")
        time.sleep(0.05)
        assert c.dbsize() == 400


def test_concurrent_rdb_saves_across_independent_stores(tmp_path):
    d1 = tmp_path / "s1"
    d2 = tmp_path / "s2"
    d1.mkdir()
    d2.mkdir()

    with CredishClient(data_dir=str(d1), persistence="rdb") as c1, \
         CredishClient(data_dir=str(d2), persistence="rdb") as c2:
        for i in range(300):
            c1.set(f"a:{i}", f"va:{i}")
            c2.set(f"b:{i}", f"vb:{i}")

        t1 = threading.Thread(target=c1.save)
        t2 = threading.Thread(target=c2.save)
        t1.start()
        t2.start()
        t1.join()
        t2.join()

    with CredishClient(data_dir=str(d1), persistence="rdb") as c1, \
         CredishClient(data_dir=str(d2), persistence="rdb") as c2:
        assert c1.dbsize() == 300
        assert c2.dbsize() == 300
        assert c1.get("a:42") == b"va:42"
        assert c2.get("b:42") == b"vb:42"


def test_list_wrongtype_and_convenience_wrappers(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        c.set("s", "hello")
        with pytest.raises(TypeError, match="WRONGTYPE"):
            c.lrange("s", 0, -1)
        with pytest.raises(TypeError, match="WRONGTYPE"):
            c.llen("s")

        assert c.incr("cnt") == 1
        assert c.decr("cnt") == 0
        assert c.decrby("cnt", 5) == -5
        assert c.setnx("nx", "first") is True
        assert c.setnx("nx", "second") is False
        assert c.get("nx") == b"first"
        assert c.setex("sx", 10, "ok") is True
        assert c.ttl("sx") > 0
        assert c.psetex("px", 5000, "ok") is True
        assert c.pttl("px") > 0

        with pytest.raises(NotImplementedError):
            c.keys("*")
        with pytest.raises(NotImplementedError):
            c.sadd("set", "a")


def test_bulk_insert_and_delete_shrinks_cleanly(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        keys = [f"shrink:{i}" for i in range(2000)]
        for k in keys:
            c.set(k, "x")
        assert c.dbsize() == 2000
        assert c.delete(*keys) == 2000
        assert c.dbsize() == 0
        c.set("after", "ok")
        assert c.get("after") == b"ok"


def test_closed_client_and_session_raise_value_error(tmp_path):
    c = CredishClient(data_dir=str(tmp_path), persistence="none")
    sess = c.session(db=2)
    c.set("k", "v")
    c.close()
    # Repeated close is a no-op
    c.close()

    for call in [
        lambda: c.ping(),
        lambda: c.select(1),
        lambda: c.get("k"),
        lambda: c.set("k2", "v2"),
        lambda: c.dbsize(),
        lambda: c.save(),
        lambda: c.bgsave(),
        lambda: c.hset("h", "f", "v"),
        lambda: c.lpush("l", "a"),
        lambda: c.zadd("z", {"m": 1.0}),
        lambda: sess.get("k"),
        lambda: sess.ping(),
    ]:
        with pytest.raises(ValueError, match="closed"):
            call()


def test_bgsave_immediate_close_is_safe(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        for i in range(1500):
            c.set(f"bg:{i}", f"val:{i}")
        started = c.bgsave()
        assert isinstance(started, bool)
        assert started is True

    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        assert c.dbsize() == 1500
        assert c.get("bg:999") == b"val:999"


def test_aof_truncates_corrupt_tail_on_reopen(tmp_path):
    aof_path = tmp_path / "credish.aof"
    with CredishClient(data_dir=str(tmp_path), persistence="aof", aof_fsync="always") as c:
        c.set("good1", "v1")
        c.set("good2", 42)

    # Simulate crash mid-record at EOF
    with open(aof_path, "ab") as f:
        f.write(b"*3\r\n$3\r\nSET\r\n$3\r\nbad\r\n$999\r\ntruncated")

    with CredishClient(data_dir=str(tmp_path), persistence="aof", aof_fsync="always") as c:
        assert c.get("good1") == b"v1"
        assert c.get("good2", native=True) == 42
        assert c.get("bad") is None
        c.set("after_truncate", "clean")

    with CredishClient(data_dir=str(tmp_path), persistence="aof") as c:
        assert c.get("good1") == b"v1"
        assert c.get("after_truncate") == b"clean"


def test_set_expire_validation(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        with pytest.raises(DataError):
            c.set("k", "v", ex=5, px=5000)
        with pytest.raises(DataError):
            c.set("k", "v", ex=0)
        with pytest.raises(DataError):
            c.set("k", "v", ex=-10)
        with pytest.raises(DataError):
            c.set("k", "v", px=0)
        with pytest.raises(DataError):
            c.set("k", "v", px=-1)


def test_incrby_strict_parsing_overflow_and_int_encoding(tmp_path):
    max_i64 = (1 << 63) - 1
    min_i64 = -(1 << 63)

    with CredishClient(data_dir=str(tmp_path), persistence="aof", aof_fsync="always") as c:
        c.set("num", 10)
        assert c.incrby("num", 5) == 15
        assert isinstance(c.get("num", native=True), int)
        assert c.get("num", native=True) == 15

        c.set("bad_space", " 12")
        with pytest.raises(ValueError):
            c.incrby("bad_space", 1)

        c.set("bad_tail", "12abc")
        with pytest.raises(ValueError):
            c.incrby("bad_tail", 1)

        c.set("edge_max", str(max_i64))
        with pytest.raises(OverflowError):
            c.incrby("edge_max", 1)

        c.set("edge_min", str(min_i64))
        with pytest.raises(OverflowError):
            c.incrby("edge_min", -1)

        c.hset("h", "n", 7)
        assert c.hincrby("h", "n", 3) == 10
        assert c.hget("h", "n", native=True) == 10
        c.hset("h", "max", str(max_i64))
        with pytest.raises(OverflowError):
            c.hincrby("h", "max", 1)
        c.hset("h", "tail", "5x")
        with pytest.raises(ValueError):
            c.hincrby("h", "tail", 1)

    with CredishClient(data_dir=str(tmp_path), persistence="aof") as c:
        assert isinstance(c.get("num", native=True), int)
        assert c.get("num", native=True) == 15


def test_empty_hash_and_zset_delete_key(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="aof", aof_fsync="always") as c:
        c.hset("h", mapping={"f1": "v1", "f2": "v2"})
        assert c.hdel("h", "f1", "f2") == 2
        assert c.exists("h") == 0
        assert c.type("h") == "none"

        c.zadd("z", {"a": 1.0, "b": 2.0})
        assert c.zrem("z", "a", "b") == 2
        assert c.exists("z") == 0
        assert c.type("z") == "none"
        assert c.dbsize() == 0

    with CredishClient(data_dir=str(tmp_path), persistence="aof") as c:
        assert c.exists("h") == 0
        assert c.exists("z") == 0
        assert c.dbsize() == 0


def test_concurrent_rdlock_readers_and_expiry_escalation(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        for i in range(100):
            c.set(f"s:{i}", i)
        c.rpush("list:k", "a", "b", "c")
        c.hset("hash:k", mapping={f"f:{i}": i for i in range(50)})
        c.zadd("zset:k", {f"m:{i}": float(i) for i in range(50)})
        c.set("exp:k", "soon", px=40)

        errors = []
        stop = threading.Event()

        def reader():
            while not stop.is_set():
                try:
                    assert c.get("s:10", native=True) == 10
                    assert c.exists("s:10") == 1
                    assert c.lrange("list:k", 0, -1) == [b"a", b"b", b"c"]
                    assert c.hget("hash:k", "f:7", native=True) == 7
                    assert len(c.hgetall("hash:k", native=True)) == 50
                    assert c.zscore("zset:k", "m:5") == 5.0
                    assert c.zrank("zset:k", "m:5") == 5
                    c.get("exp:k")
                    c.exists("exp:k")
                    c.ttl("exp:k")
                except Exception as exc:
                    errors.append(exc)

        threads = [threading.Thread(target=reader) for _ in range(6)]
        for t in threads:
            t.start()
        time.sleep(0.12)
        stop.set()
        for t in threads:
            t.join()

        assert errors == []
        assert c.exists("exp:k") == 0

