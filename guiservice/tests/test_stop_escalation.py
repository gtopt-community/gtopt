"""Stop escalation of a running gtopt job (graceful signal handling).

gtopt: 1st SIGTERM = graceful stop (exit 4/5), 2nd = fast stop, 3rd =
immediate exit (6); SIGKILL only on an explicit force request after that.
"""

from unittest.mock import MagicMock, patch

import pytest
import requests

from guiservice.app import (
    STOP_STAGES,
    StopEscalation,
    annotate_stopped_job,
    app,
)


@pytest.fixture
def client():
    app.config["TESTING"] = True
    with app.test_client() as c:
        yield c


def _ws_answer(stopped=True, message="SIGTERM sent to job process"):
    resp = MagicMock()
    resp.json.return_value = {"mode": "force", "message": message, "stopped": stopped}
    resp.raise_for_status.return_value = None
    return resp


def _modes(mock_post):
    return [c.kwargs["params"]["mode"] for c in mock_post.call_args_list]


# -- StopEscalation ----------------------------------------------------------


def test_escalation_one_sigterm_per_request_kill_only_on_force():
    esc = StopEscalation()
    assert [esc.next_action("t", force=False) for _ in range(3)] == [
        ("force", "graceful"),
        ("force", "fast"),
        ("force", "immediate"),
    ]
    assert esc.level("t") == 3
    # A plain request past the immediate exit sends nothing more ...
    assert esc.next_action("t", force=False) == (None, "immediate")
    # ... only an explicit force kills.
    assert esc.next_action("t", force=True) == ("kill", "kill")
    assert esc.level("t") == 3
    assert esc.level("other") == 0


def test_force_escalates_one_step_too():
    esc = StopEscalation()
    assert esc.next_action("t", force=True) == ("force", "graceful")
    assert esc.next_action("t", force=True) == ("force", "fast")


def test_undo_and_forget():
    esc = StopEscalation()
    esc.next_action("t", force=False)
    esc.next_action("t", force=False)
    esc.undo("t")
    assert esc.level("t") == 1
    esc.undo("t")
    assert esc.level("t") == 0
    esc.undo("t")  # nothing to undo
    assert esc.level("t") == 0
    esc.next_action("t", force=False)
    esc.forget("t")
    assert esc.level("t") == 0
    esc.next_action("a", force=False)
    esc.reset()
    assert esc.level("a") == 0


def test_stages_order():
    assert STOP_STAGES == ("graceful", "fast", "immediate")


# -- annotate_stopped_job ----------------------------------------------------


@pytest.mark.parametrize(
    ("code", "outcome", "message"),
    [
        (4, "complete", "Stopped on request: outputs complete"),
        (5, "incomplete", "Stopped on request: outputs incomplete (cuts and status saved)"),
        (6, "immediate", "Stopped immediately on request: outputs incomplete"),
    ],
)
def test_annotate_stop_exit_codes(code, outcome, message):
    data = {
        "status": "failed",
        "error": f"gtopt exited with code {code}; see the job logs (GET /api/jobs/<token>/logs)",
    }
    out = annotate_stopped_job(data)
    assert out["status"] == "failed"  # API unchanged
    assert out["stopped_on_request"] is True
    assert out["stop_outcome"] == outcome
    assert out["stop_message"] == message


@pytest.mark.parametrize(
    "data",
    [
        {"status": "failed", "error": "gtopt exited with code 3; see the job logs"},
        {"status": "failed", "error": "gtopt was terminated by SIGKILL; see the job logs"},
        {"status": "failed"},
        {"status": "completed"},
        {"status": "running", "error": "gtopt exited with code 4"},
    ],
)
def test_annotate_leaves_other_jobs_alone(data):
    before = dict(data)
    assert annotate_stopped_job(data) == before


def test_annotate_non_dict_passthrough():
    assert annotate_stopped_job(["x"]) == ["x"]


# -- /api/solve/stop ---------------------------------------------------------


@patch("guiservice.app.http_requests.post")
def test_stop_route_escalates_then_kills_only_on_force(mock_post, client):
    mock_post.return_value = _ws_answer()
    stages = []
    for _ in range(3):
        data = client.post("/api/solve/stop/tok-e").get_json()
        stages.append((data["stage"], data["stop_requests"], data["stopped"]))
    assert stages == [("graceful", 1, True), ("fast", 2, True), ("immediate", 3, True)]
    assert (
        "saves cuts and writes its outputs"
        in client.post("/api/solve/stop/tok-x").get_json()["message"]
    )
    assert _modes(mock_post) == ["force"] * 4

    # 4th plain request: nothing is sent, the user is told to force.
    data = client.post("/api/solve/stop/tok-e").get_json()
    assert data == {
        "mode": "soft",
        "stage": "immediate",
        "stop_requests": 3,
        "message": data["message"],
        "stopped": False,
    }
    assert "Force Stop" in data["message"]
    assert mock_post.call_count == 4

    # Explicit force: SIGKILL (webservice mode=kill), the last resort.
    data = client.post("/api/solve/stop/tok-e?mode=force").get_json()
    assert data["stage"] == "kill" and data["stopped"] is True
    assert "SIGKILL" in data["message"]
    assert _modes(mock_post)[-1] == "kill"


@patch("guiservice.app.http_requests.post")
def test_stop_route_not_running_is_not_counted(mock_post, client):
    mock_post.return_value = _ws_answer(stopped=False, message="Job is not running")
    data = client.post("/api/solve/stop/tok-n").get_json()
    assert data["stopped"] is False
    assert data["message"] == "Job is not running"
    assert data["stop_requests"] == 0


@patch("guiservice.app.http_requests.post")
def test_stop_route_non_dict_answer(mock_post, client):
    resp = MagicMock()
    resp.json.return_value = ["odd"]
    resp.raise_for_status.return_value = None
    mock_post.return_value = resp
    data = client.post("/api/solve/stop/tok-o").get_json()
    assert data["result"] == ["odd"]
    assert data["stop_requests"] == 0  # no "stopped": not counted


def test_stop_route_rejects_unknown_mode(client):
    resp = client.post("/api/solve/stop/tok-1?mode=kill")
    assert resp.status_code == 400
    assert "Invalid mode" in resp.get_json()["error"]


@patch("guiservice.app.http_requests.post")
def test_stop_route_connection_error_is_not_counted(mock_post, client):
    mock_post.side_effect = requests.ConnectionError("refused")
    assert client.post("/api/solve/stop/tok-c").status_code == 502
    mock_post.side_effect = None
    mock_post.return_value = _ws_answer()
    assert client.post("/api/solve/stop/tok-c").get_json()["stage"] == "graceful"


def _http_error(status):
    err = requests.HTTPError("bad")
    err.response = MagicMock()
    err.response.status_code = status
    return err


@patch("guiservice.app.http_requests.post")
def test_stop_route_http_error_is_not_counted(mock_post, client):
    mock_post.side_effect = _http_error(404)
    resp = client.post("/api/solve/stop/tok-h")
    assert resp.status_code == 404
    mock_post.side_effect = None
    mock_post.return_value = _ws_answer()
    assert client.post("/api/solve/stop/tok-h").get_json()["stop_requests"] == 1


@patch("guiservice.app.http_requests.post")
def test_stop_route_kill_unsupported_by_webservice(mock_post, client):
    mock_post.return_value = _ws_answer()
    for _ in range(3):
        client.post("/api/solve/stop/tok-k")
    mock_post.return_value = None
    mock_post.side_effect = _http_error(400)
    resp = client.post("/api/solve/stop/tok-k?mode=force")
    assert resp.status_code == 400
    assert "mode=kill unsupported" in resp.get_json()["error"]
    # The SIGTERM count is unchanged by a failed kill.
    mock_post.side_effect = None
    mock_post.return_value = _ws_answer()
    assert client.post("/api/solve/stop/tok-k?mode=force").get_json()["stage"] == "kill"


# -- /api/solve/status -------------------------------------------------------


@patch("guiservice.app.http_requests.post")
@patch("guiservice.app.http_requests.get")
def test_status_marks_stop_and_resets_escalation(mock_get, mock_post, client):
    mock_post.return_value = _ws_answer()
    client.post("/api/solve/stop/tok-s")
    resp = MagicMock()
    resp.json.return_value = {
        "token": "tok-s",
        "status": "failed",
        "error": "gtopt exited with code 4; see the job logs (GET /api/jobs/<token>/logs)",
    }
    resp.raise_for_status.return_value = None
    mock_get.return_value = resp
    data = client.get("/api/solve/status/tok-s").get_json()
    assert data["status"] == "failed"
    assert data["stopped_on_request"] is True
    assert data["stop_outcome"] == "complete"
    # A finished job forgets its stop requests (a re-run starts afresh).
    assert client.post("/api/solve/stop/tok-s").get_json()["stage"] == "graceful"


@patch("guiservice.app.http_requests.post")
@patch("guiservice.app.http_requests.get")
def test_status_running_keeps_escalation(mock_get, mock_post, client):
    mock_post.return_value = _ws_answer()
    client.post("/api/solve/stop/tok-r")
    resp = MagicMock()
    resp.json.return_value = {"token": "tok-r", "status": "running"}
    resp.raise_for_status.return_value = None
    mock_get.return_value = resp
    data = client.get("/api/solve/status/tok-r").get_json()
    assert "stopped_on_request" not in data
    assert client.post("/api/solve/stop/tok-r").get_json()["stage"] == "fast"


@patch("guiservice.app.http_requests.post")
def test_kill_that_reaches_nothing_or_fails_keeps_the_count(mock_post, client):
    mock_post.return_value = _ws_answer()
    for _ in range(3):
        client.post("/api/solve/stop/tok-z")
    mock_post.return_value = _ws_answer(stopped=False, message="Job is not running")
    data = client.post("/api/solve/stop/tok-z?mode=force").get_json()
    assert data["stage"] == "kill" and data["stopped"] is False
    assert data["stop_requests"] == 3
    mock_post.side_effect = requests.ConnectionError("refused")
    assert client.post("/api/solve/stop/tok-z?mode=force").status_code == 502
    mock_post.side_effect = None
    mock_post.return_value = _ws_answer()
    assert client.post("/api/solve/stop/tok-z?mode=force").get_json()["stage"] == "kill"
