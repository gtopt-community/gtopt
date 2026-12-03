"""Per-job webservice keys, CSRF / bind policy options and the gunicorn server."""

# pylint: disable=protected-access

import json
import os
import stat
import sys
import types
from unittest.mock import MagicMock, patch

import pytest
from flask.testing import FlaskClient

import guiservice._job_keys as jk
import guiservice._security as security
import guiservice.app as gui_app
from guiservice.app import app

KEY_A = "A" * 43
KEY_B = "b-" + "x" * 41
TOKEN_A = "11111111-2222-3333-4444-555555555555"
TOKEN_B = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"


@pytest.fixture
def client():
    app.config["TESTING"] = True
    with app.test_client() as c:
        yield c


@pytest.fixture
def keys_file(tmp_path, monkeypatch):
    """A fresh job-key file for this test (and a fresh store cache)."""
    path = tmp_path / "state" / "keys.json"
    monkeypatch.setenv(jk.JOB_KEYS_FILE_ENV, str(path))
    monkeypatch.setattr(gui_app, "_job_key_stores", {})
    return path


def _resp(payload):
    resp = MagicMock()
    resp.json.return_value = payload
    resp.raise_for_status.return_value = None
    return resp


# ---------------------------------------------------------------------------
# _job_keys
# ---------------------------------------------------------------------------


class TestKeysFile:
    def test_default_under_xdg_state(self):
        assert jk.default_keys_file({"XDG_STATE_HOME": "/s"}) == "/s/gtopt/gui_job_keys.json"

    def test_default_without_xdg(self, monkeypatch):
        monkeypatch.setenv("HOME", "/h")
        assert jk.default_keys_file({}) == "/h/.local/state/gtopt/gui_job_keys.json"

    def test_explicit_and_none(self):
        assert jk.default_keys_file({jk.JOB_KEYS_FILE_ENV: " /k.json "}) == "/k.json"
        assert jk.default_keys_file({jk.JOB_KEYS_FILE_ENV: "None"}) is None


class TestJobKeyStore:
    def test_memory_only(self):
        store = jk.JobKeyStore(None)
        assert store.put(TOKEN_A, KEY_A)
        assert store.get(TOKEN_A) == KEY_A
        assert store.get(TOKEN_B) is None
        assert store.recent() == [KEY_A]

    def test_rejects_malformed(self):
        store = jk.JobKeyStore(None)
        assert not store.put("../x", KEY_A)
        assert not store.put(TOKEN_A, "short")
        assert not store.put(TOKEN_A, "bad key with spaces and long enough")
        assert not store.recent()
        assert not jk.valid_key(None)
        assert not jk.valid_token(3)

    def test_persisted_private_and_shared(self, tmp_path):
        path = tmp_path / "d" / "keys.json"
        first = jk.JobKeyStore(str(path))
        first.put(TOKEN_A, KEY_A)
        assert stat.S_IMODE(os.stat(path).st_mode) == 0o600
        assert json.loads(path.read_text()) == {TOKEN_A: KEY_A}
        # A second process (worker) sees the key on a miss.
        second = jk.JobKeyStore(str(tmp_path / "other.json"))
        second.path = str(path)
        assert second.get(TOKEN_A) == KEY_A
        first.put(TOKEN_B, KEY_B)
        assert second.recent() == [KEY_B, KEY_A]
        assert second.recent(limit=1) == [KEY_B]

    def test_reload_ignores_bad_files(self, tmp_path):
        path = tmp_path / "keys.json"
        path.write_text("not json")
        assert not jk.JobKeyStore(str(path)).recent()
        path.write_text("[1, 2]")
        assert not jk.JobKeyStore(str(path)).recent()
        path.write_text(json.dumps({TOKEN_A: KEY_A, "../bad": KEY_B, TOKEN_B: 7}))
        assert jk.JobKeyStore(str(path)).recent() == [KEY_A]

    def test_eviction(self, monkeypatch):
        monkeypatch.setattr(jk, "MAX_STORED_KEYS", 2)
        store = jk.JobKeyStore(None)
        for i in range(3):
            store.put(f"tok{i}", f"{'k' * 20}{i}")
        assert store.get("tok0") is None
        assert store.recent() == ["k" * 20 + "2", "k" * 20 + "1"]

    def test_save_failure_cleans_temp(self, tmp_path):
        store = jk.JobKeyStore(str(tmp_path / "keys.json"))
        with patch.object(jk.os, "replace", side_effect=OSError("disk full")):
            with pytest.raises(OSError):
                store.put(TOKEN_A, KEY_A)
        assert [p.name for p in tmp_path.iterdir()] == []

    def test_save_failure_temp_already_gone(self, tmp_path):
        store = jk.JobKeyStore(str(tmp_path / "keys.json"))

        def _vanish(src, _dst):
            os.unlink(src)
            raise OSError("gone")

        with patch.object(jk.os, "replace", side_effect=_vanish):
            with pytest.raises(OSError):
                store.put(TOKEN_A, KEY_A)


# ---------------------------------------------------------------------------
# GUI proxy routes send / keep the keys
# ---------------------------------------------------------------------------


class TestProxyKeys:
    def test_submit_keeps_key_server_side(self, client, keys_file):
        payload = {"token": TOKEN_A, "status": "pending", "jobKey": KEY_A}
        with patch.object(gui_app.http_requests, "post", return_value=_resp(payload)):
            resp = client.post(
                "/api/solve/submit",
                json={"case_name": "c", "system": {}},
                headers={"X-GTOpt-GUI": "1"},
            )
        body = resp.get_json()
        assert resp.status_code == 200
        assert "jobKey" not in body
        assert body["token"] == TOKEN_A
        assert json.loads(keys_file.read_text()) == {TOKEN_A: KEY_A}

    def test_submit_malformed_key_not_stored(self, client, keys_file, caplog):
        payload = {"token": TOKEN_A, "jobKey": "bad key"}
        with patch.object(gui_app.http_requests, "post", return_value=_resp(payload)):
            resp = client.post(
                "/api/solve/submit",
                json={"case_name": "c", "system": {}},
                headers={"X-GTOpt-GUI": "1"},
            )
        assert "jobKey" not in resp.get_json()
        assert not keys_file.exists()
        assert "malformed job key" in caplog.text

    @pytest.mark.usefixtures("keys_file")
    def test_job_routes_send_key(self, client):
        gui_app.job_key_store().put(TOKEN_A, KEY_A)
        with patch.object(gui_app.http_requests, "get", return_value=_resp({})) as get:
            client.get(f"/api/solve/status/{TOKEN_A}")
            client.get(f"/api/solve/monitor/{TOKEN_A}")
            client.get(f"/api/solve/job_logs/{TOKEN_A}")
        for call in get.call_args_list:
            assert call.kwargs["headers"][jk.JOB_KEY_HEADER] == KEY_A
        with patch.object(gui_app.http_requests, "post", return_value=_resp({})) as post:
            client.post(f"/api/solve/stop/{TOKEN_A}", headers={"X-GTOpt-GUI": "1"})
        assert post.call_args.kwargs["headers"][jk.JOB_KEY_HEADER] == KEY_A

    @pytest.mark.usefixtures("keys_file")
    def test_unknown_job_sends_no_key(self):
        assert jk.JOB_KEY_HEADER not in gui_app._ws_headers(TOKEN_B)
        assert jk.JOB_KEY_HEADER not in gui_app._ws_headers(all_jobs=True)
        assert not gui_app._ws_headers()

    @pytest.mark.usefixtures("keys_file")
    def test_list_sends_all_keys(self, client, monkeypatch):
        monkeypatch.setenv(gui_app.WEBSERVICE_API_TOKEN_ENV, "api")
        store = gui_app.job_key_store()
        store.put(TOKEN_A, KEY_A)
        store.put(TOKEN_B, KEY_B)
        with patch.object(gui_app.http_requests, "get", return_value=_resp({"jobs": []})) as get:
            client.get("/api/solve/jobs")
        headers = get.call_args.kwargs["headers"]
        assert headers[jk.JOB_KEY_HEADER] == f"{KEY_B},{KEY_A}"
        assert headers["Authorization"] == "Bearer api"

    @pytest.mark.usefixtures("keys_file")
    def test_store_cached_per_path(self):
        assert gui_app.job_key_store() is gui_app.job_key_store()


# ---------------------------------------------------------------------------
# CSRF option and non-loopback bind policy
# ---------------------------------------------------------------------------


class TestCsrfAndBindPolicy:
    def test_csrf_required_modes(self):
        assert security.csrf_required({})
        assert security.csrf_required({security.CSRF_ENV: " "})
        assert not security.csrf_required({security.CSRF_ENV: "OFF"})
        with pytest.raises(ValueError, match="invalid"):
            security.csrf_required({security.CSRF_ENV: "maybe"})

    def test_bind_policy(self):
        off_auth = {security.AUTH_MODE_ENV: "off"}
        off_csrf = {security.CSRF_ENV: "off"}
        assert security.bind_policy_error("127.0.0.1", off_auth) is None
        assert security.bind_policy_error("10.0.0.1", {}) is None
        err = security.bind_policy_error("10.0.0.1", {**off_auth, **off_csrf})
        assert err and "GTOPT_GUI_AUTH=off and GTOPT_GUI_CSRF=off" in err
        assert "GTOPT_GUI_CSRF=off" in (security.bind_policy_error("0.0.0.0", off_csrf) or "")  # noqa: S104
        insecure = {**off_auth, security.ALLOW_INSECURE_ENV: "yes"}
        assert security.bind_policy_error("10.0.0.1", insecure) is None

    @staticmethod
    def _plain_post():
        """POST without the X-GTOpt-GUI header (plain FlaskClient)."""
        return FlaskClient(app).post("/api/case/validate", json={})

    def test_csrf_on_by_default(self):
        assert self._plain_post().status_code == 403

    def test_csrf_off_allows_post_without_header(self, monkeypatch):
        monkeypatch.setenv(security.CSRF_ENV, "off")
        assert self._plain_post().status_code != 403

    def test_invalid_csrf_value_keeps_check(self, monkeypatch):
        monkeypatch.setenv(security.CSRF_ENV, "bogus")
        assert self._plain_post().status_code == 403

    def test_run_server_refuses_insecure_public_bind(self, monkeypatch, capsys):
        monkeypatch.setenv(security.CSRF_ENV, "off")
        with pytest.raises(SystemExit) as exc:
            gui_app.run_server("10.0.0.1", 5001)
        assert exc.value.code == 2
        assert "refusing to serve" in capsys.readouterr().err

    def test_run_server_invalid_csrf_exits(self, monkeypatch):
        monkeypatch.setenv(security.CSRF_ENV, "maybe")
        with pytest.raises(SystemExit) as exc:
            gui_app.run_server("127.0.0.1", 5001)
        assert exc.value.code == 2


# ---------------------------------------------------------------------------
# gunicorn
# ---------------------------------------------------------------------------


def _fake_gunicorn():
    runs = []

    class BaseApplication:  # pylint: disable=no-member
        def __init__(self):
            self.cfg = MagicMock()
            self.load_config()

        def run(self):
            runs.append((self.cfg, self.load()))

    base = types.ModuleType("gunicorn.app.base")
    base.BaseApplication = BaseApplication  # type: ignore[attr-defined]
    pkg = types.ModuleType("gunicorn")
    app_pkg = types.ModuleType("gunicorn.app")
    return {"gunicorn": pkg, "gunicorn.app": app_pkg, "gunicorn.app.base": base}, runs


class TestGunicorn:
    def test_gunicorn_serves_the_app(self, monkeypatch):
        monkeypatch.setenv(gui_app.SERVER_ENV, "gunicorn")
        monkeypatch.setenv(gui_app.WORKERS_ENV, "3")
        monkeypatch.setenv(gui_app.THREADS_ENV, "zero")
        modules, runs = _fake_gunicorn()
        with patch.dict(sys.modules, modules), patch.object(app, "run") as run:
            gui_app._serve("::1", 5001, False)
        run.assert_not_called()
        cfg, served = runs[0]
        assert served is app
        settings = {c.args[0]: c.args[1] for c in cfg.set.call_args_list}
        assert settings["bind"] == "[::1]:5001"
        assert settings["workers"] == 3
        assert settings["threads"] == 4

    def test_gunicorn_ipv4_bind(self, monkeypatch):
        monkeypatch.setenv(gui_app.SERVER_ENV, "gunicorn")
        modules, runs = _fake_gunicorn()
        with patch.dict(sys.modules, modules):
            gui_app._serve("127.0.0.1", 5002, False)
        settings = {c.args[0]: c.args[1] for c in runs[0][0].set.call_args_list}
        assert settings["bind"] == "127.0.0.1:5002"
        assert settings["workers"] == 2

    def test_gunicorn_missing(self, monkeypatch):
        monkeypatch.setenv(gui_app.SERVER_ENV, "gunicorn")
        with patch.dict(sys.modules, {"gunicorn": None, "gunicorn.app.base": None}):
            with pytest.raises(SystemExit):
                gui_app._serve("127.0.0.1", 5001, False)

    def test_debug_never_uses_gunicorn(self, monkeypatch):
        monkeypatch.setenv(gui_app.SERVER_ENV, "gunicorn")
        with patch.object(app, "run") as run:
            gui_app._serve("127.0.0.1", 5001, True)
        run.assert_called_once()
