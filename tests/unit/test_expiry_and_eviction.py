import time

import pytest
from credish import CredishClient


@pytest.fixture
def client(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="none") as c:
        yield c


def test_expired_key_deleted_immediately_on_lookup(client):
    client.set("k", "v", px=20)
    time.sleep(0.04)

    # First read triggers immediate eviction; subsequent checks also see missing.
    assert client.get("k") is None
    assert client.exists("k") == 0
    assert client.ttl("k") == -2
    assert client.pttl("k") == -2
    assert client.type("k") == "none"
    assert client.dbsize() == 0


def test_zero_and_negative_expire_evicts_immediately(client):
    client.set("k1", "v1")
    assert client.expire("k1", 0) is True
    assert client.get("k1") is None
    assert client.exists("k1") == 0
    assert client.dbsize() == 0

    client.set("k2", "v2")
    assert client.pexpire("k2", 0) is True
    assert client.get("k2") is None
    assert client.ttl("k2") == -2

    client.set("k3", "v3")
    assert client.pexpire("k3", -10) is True
    assert client.get("k3") is None
    assert client.dbsize() == 0

    assert client.expire("missing", 0) is False
    assert client.pexpire("missing", 0) is False


def test_persist_on_expired_key_evicts_instead_of_resurrecting(client):
    client.set("k", "v", px=15)
    time.sleep(0.03)

    assert client.persist("k") is False
    assert client.get("k") is None
    assert client.exists("k") == 0
    assert client.dbsize() == 0


def test_set_overwrite_clears_previous_or_expired_ttl(client):
    # Overwriting an active TTL without ex/px must remove the TTL.
    client.set("k1", "v1", ex=60)
    assert client.ttl("k1") > 0
    client.set("k1", "v2")
    assert client.ttl("k1") == -1
    assert client.get("k1") == b"v2"

    # Overwriting an already-expired key must not leave the stale deadline behind.
    client.set("k2", "old", px=15)
    time.sleep(0.03)
    client.set("k2", "fresh")
    assert client.get("k2") == b"fresh"
    assert client.ttl("k2") == -1


def test_set_nx_and_xx_respect_expired_keys(client):
    client.set("nx_key", "old", px=15)
    client.set("xx_key", "old", px=15)
    time.sleep(0.03)

    assert client.set("nx_key", "new", nx=True) is True
    assert client.get("nx_key") == b"new"

    assert client.set("xx_key", "new", xx=True) is None
    assert client.get("xx_key") is None
    assert client.dbsize() == 1


def test_dbsize_excludes_expired_keys_immediately(client):
    for i in range(10):
        client.set(f"temp:{i}", "v", px=15)
    client.set("perm", "v")
    time.sleep(0.03)

    # Even without reading individual keys, dbsize purges expired keys.
    assert client.dbsize() == 1


def test_active_background_sweep_evicts_unread_keys(client):
    for i in range(50):
        client.set(f"sweep:{i}", "v", px=20)
    time.sleep(0.35)

    assert client.dbsize() == 0
    for i in range(50):
        assert client.get(f"sweep:{i}") is None


def test_expired_containers_are_evicted_on_access(client):
    client.hset("h", "f", "1")
    client.pexpire("h", 15)
    client.rpush("l", "a")
    client.pexpire("l", 15)
    client.zadd("z", {"m": 1.0})
    client.pexpire("z", 15)
    time.sleep(0.03)

    assert client.hget("h", "f") is None
    assert client.lrange("l", 0, -1) == []
    assert client.zrange("z", 0, -1) == []
    assert client.dbsize() == 0

    # Recreating after expiry starts fresh.
    assert client.hset("h", "f2", "2") == 1
    assert client.hgetall("h") == {b"f2": b"2"}


def test_flushdb_clears_only_active_db_and_keeps_store_usable(client):
    db1 = client.session(db=1)
    client.set("k0", "v0", ex=60)
    db1.set("k1", "v1")

    assert client.flushdb() is True
    assert client.get("k0") is None
    assert client.dbsize() == 0
    assert db1.get("k1") == b"v1"
    assert db1.dbsize() == 1

    # Store remains usable after flushdb (including TTLs and close).
    assert client.set("k0_new", "ok", ex=60) is True
    assert client.get("k0_new") == b"ok"


def test_rdb_save_and_load_skip_expired_keys(tmp_path):
    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        c.set("live", "yes", ex=60)
        c.set("dead", "no", px=15)
        time.sleep(0.03)
        assert c.save() is True

    with CredishClient(data_dir=str(tmp_path), persistence="rdb") as c:
        assert c.get("live") == b"yes"
        assert c.get("dead") is None
        assert c.dbsize() == 1


def test_delete_and_exists_reject_invalid_key_type_cleanly(client):
    with pytest.raises(TypeError):
        client.delete(99)
    with pytest.raises(TypeError):
        client.exists(99)

