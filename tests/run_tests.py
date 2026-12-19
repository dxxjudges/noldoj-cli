#!/usr/bin/env python3
"""noldoj-cli 端到端测试。

用法:
    python tests/run_tests.py <noldoj 可执行文件路径>

测试会在本机启动一个 HTTP 回显服务，覆盖版本、帮助、tokeninfo、
api 子命令（查询参数 / JSON 请求体 / 自定义头 / stdin 输入）以及错误处理。
"""

import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

# 控制台可能不是 UTF-8（例如 Windows 上的 cp1252），统一改成 UTF-8 并容错，
# 避免中文测试名在输出时抛出 UnicodeEncodeError。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass


class EchoHandler(BaseHTTPRequestHandler):
    server_version = "noldoj-test"

    def _handle(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length).decode("utf-8", "replace") if length else ""
        try:
            parsed = json.loads(raw) if raw else {}
        except ValueError:
            parsed = {"_raw": raw}

        self.server.last_request = {
            "method": self.command,
            "path": self.path,
            "headers": {key.lower(): value for key, value in self.headers.items()},
            "body": raw,
            "json": parsed,
        }

        if "/error" in self.path:
            self._send(404, {"code": 40401, "reason": "NOT_FOUND", "message": "resource not found"})
            return
        if "/paginated" in self.path:
            params = parse_qs(urlparse(self.path).query)
            page = int(params.get("page", ["1"])[0])
            limit = int(params.get("limit", ["2"])[0])
            self.server.page_calls += 1
            total = 5
            start = (page - 1) * limit
            items = [{"n": index} for index in range(start + 1, min(start + limit, total) + 1)]
            self._send(200, {"code": 0, "data": items, "page": page, "pageSize": limit, "total": total})
            return
        if "/plain" in self.path:
            self.server.plain_calls += 1
            self._send(200, {"code": 0, "data": [{"a": 1}]})
            return
        if "/auth/tokeninfo" in self.path:
            self._send(200, {
                "user": {"username": "tester", "role": "user"},
                "token": {"type": "pat", "scopes": ["read", "write"], "expires_at": None},
            })
            return

        payload = dict(self.server.last_request)
        if self.command == "POST" and self.path.endswith("/submissions"):
            payload["submission_id"] = 777
        self._send(200, payload)

    def _send(self, code, payload):
        data = json.dumps(payload).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("X-Test-Response", "yes")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_GET = do_POST = do_PUT = do_DELETE = do_PATCH = _handle

    def log_message(self, *args):
        pass


def run_cli(binary, config_dir, args, stdin=None):
    command = [binary, "--config-dir", config_dir] + args
    return subprocess.run(
        command,
        input=stdin,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )


def parse_json(process, label):
    try:
        return json.loads(process.stdout.strip())
    except ValueError as exc:
        raise AssertionError(f"{label}: 输出不是合法 JSON: {process.stdout!r}") from exc


def main():
    if len(sys.argv) < 2:
        print("用法: python tests/run_tests.py <noldoj 可执行文件路径>", file=sys.stderr)
        return 2

    binary = os.path.abspath(sys.argv[1])
    if not os.path.exists(binary):
        print(f"找不到可执行文件: {binary}", file=sys.stderr)
        return 2

    server = ThreadingHTTPServer(("127.0.0.1", 0), EchoHandler)
    server.page_calls = 0
    server.plain_calls = 0
    threading.Thread(target=server.serve_forever, daemon=True).start()
    port = server.server_address[1]
    site = f"http://127.0.0.1:{port}"
    config_dir = tempfile.mkdtemp(prefix="noldoj-cli-test-")

    failures = []

    def check(name, action):
        try:
            action()
            print(f"PASS  {name}")
        except AssertionError as exc:
            failures.append(name)
            print(f"FAIL  {name}: {exc}")
        except Exception as exc:  # noqa: BLE001
            failures.append(name)
            print(f"ERROR {name}: {exc}")

    def base_args(*args):
        return ["--site", site, "--access-token", "demo-token", "--raw", *args]

    def test_version():
        proc = run_cli(binary, config_dir, ["--version"])
        assert proc.returncode == 0, f"退出码 {proc.returncode}: {proc.stderr}"
        assert "noldoj-cli" in proc.stdout, proc.stdout

    def test_help_api():
        proc = run_cli(binary, config_dir, ["help", "api"])
        assert proc.returncode == 0, proc.stderr
        assert "noldoj api" in proc.stdout, proc.stdout

    def test_tokeninfo():
        proc = run_cli(binary, config_dir, base_args("auth", "tokeninfo"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "auth tokeninfo")
        assert data["token"]["type"] == "pat", data
        assert data["user"]["username"] == "tester", data

    def test_api_get_query():
        proc = run_cli(binary, config_dir, base_args("api", "-X", "GET", "/echo/sample", "-f", "page=2", "-f", "q=hello"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api GET")
        assert data["method"] == "GET", data
        assert "page=2" in data["path"] and "q=hello" in data["path"], data["path"]
        assert data["headers"].get("authorization") == "Bearer demo-token", data["headers"]

    def test_api_post_typed():
        proc = run_cli(binary, config_dir, base_args("api", "/echo", "-X", "POST", "-f", "count=3", "-f", "ok=true", "-F", "name=alice"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api POST")
        assert data["method"] == "POST", data
        assert data["json"] == {"count": 3, "ok": True, "name": "alice"}, data["json"]
        assert "application/json" in data["headers"].get("content-type", ""), data["headers"]

    def test_api_header_and_include():
        proc = run_cli(binary, config_dir, base_args("api", "/echo", "-i", "-H", "X-Custom: hi"))
        assert proc.returncode == 0, proc.stderr
        lowered = proc.stdout.lower()
        assert "http/" in lowered and " 200" in lowered, proc.stdout
        assert "x-test-response" in lowered, proc.stdout
        assert '"x-custom":"hi"' in lowered or '"x-custom": "hi"' in lowered, proc.stdout

    def test_api_stdin_body():
        proc = run_cli(binary, config_dir, base_args("api", "PUT", "/echo", "--input", "-"),
                       stdin='{"title":"abc"}')
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api --input")
        assert data["method"] == "PUT", data
        assert json.loads(data["body"]) == {"title": "abc"}, data["body"]

    def test_api_error():
        proc = run_cli(binary, config_dir, ["--site", site, "api", "/error"])
        assert proc.returncode != 0, "404 应返回非零退出码"
        assert "resource not found" in (proc.stderr + proc.stdout), proc.stderr

    def test_config_path():
        proc = run_cli(binary, config_dir, ["config", "path"])
        assert proc.returncode == 0, proc.stderr
        assert "config.json" in proc.stdout and "credentials.json" in proc.stdout, proc.stdout
        assert "主密钥" in proc.stdout, proc.stdout

    def test_credentials_encrypted():
        secret = "tok-9f3a7c1d5e8b2a4f"
        enc_dir = tempfile.mkdtemp(prefix="noldoj-cli-enc-")
        proc = run_cli(binary, enc_dir, ["site", "add", "--name", "enc", "--url", site + "/api/v1",
                                         "--token", secret])
        assert proc.returncode == 0, proc.stderr

        cred_path = os.path.join(enc_dir, "credentials.json")
        with open(cred_path, "r", encoding="utf-8") as handle:
            content = handle.read()
        assert secret not in content, "私人令牌不应以明文出现在 credentials.json 中"
        assert '"ct"' in content and '"mac"' in content, content

        key_file = os.path.join(enc_dir, "master.key")
        if os.path.exists(key_file):
            with open(key_file, "r", encoding="utf-8") as handle:
                key_text = handle.read().strip()
            assert len(key_text) == 64, "回退主密钥文件应为 64 位十六进制（256 位）"

        listed = run_cli(binary, enc_dir, ["site", "list"])
        assert listed.returncode == 0, listed.stderr
        assert "enc" in listed.stdout and "[私人令牌]" in listed.stdout, listed.stdout

    def test_api_field_short_flags():
        proc = run_cli(binary, config_dir, base_args(
            "api", "/shortflags", "-X", "POST", "-f", "count=3", "-F", "label=3"
        ))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api -f/-F")
        assert data["json"] == {"count": 3, "label": "3"}, data["json"]

    def test_api_paginate():
        server.page_calls = 0
        proc = run_cli(binary, config_dir, base_args("api", "/paginated", "--paginate", "-F", "limit=2"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api --paginate")
        assert data == [{"n": 1}, {"n": 2}, {"n": 3}, {"n": 4}, {"n": 5}], data
        assert server.page_calls == 3, f"应按 3 页请求，实际 {server.page_calls}"

    def test_api_paginate_single_page():
        server.plain_calls = 0
        proc = run_cli(binary, config_dir, base_args("api", "/plain", "--paginate"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "api --paginate 不分页")
        assert data == {"code": 0, "data": [{"a": 1}]}, data
        assert server.plain_calls == 1, f"不分页接口应只请求一次，实际 {server.plain_calls}"

    def test_api_jq():
        proc = run_cli(binary, config_dir, base_args("api", "/auth/tokeninfo", "--jq", ".token.scopes"))
        assert proc.returncode == 0, proc.stderr
        assert parse_json(proc, "jq .token.scopes") == ["read", "write"], proc.stdout

        proc2 = run_cli(binary, config_dir, base_args(
            "api", "/auth/tokeninfo", "--jq", ".user | {name: .username, role}"
        ))
        assert proc2.returncode == 0, proc2.stderr
        assert parse_json(proc2, "jq 对象构造") == {"name": "tester", "role": "user"}, proc2.stdout

    def test_api_jq_with_paginate():
        server.page_calls = 0
        proc = run_cli(binary, config_dir, base_args(
            "api", "/paginated", "--paginate", "-F", "limit=2", "--jq", ".[] | .n"
        ))
        assert proc.returncode == 0, proc.stderr
        assert parse_json(proc, "jq + paginate") == [1, 2, 3, 4, 5], proc.stdout

    def test_input_unified():
        proc = run_cli(binary, config_dir, base_args(
            "api", "/inline", "-X", "POST", "--input", '{"a":1,"b":"x"}'
        ))
        assert proc.returncode == 0, proc.stderr
        assert parse_json(proc, "input 内联 JSON")["json"] == {"a": 1, "b": "x"}, proc.stdout

        body_file = os.path.join(config_dir, "body.json")
        with open(body_file, "w", encoding="utf-8") as handle:
            handle.write('{"enabled": true}')
        proc2 = run_cli(binary, config_dir, base_args("user", "set-submission-enabled", "--input", body_file))
        assert proc2.returncode == 0, proc2.stderr
        assert server.last_request["json"] == {"enabled": True}, server.last_request["json"]

        proc3 = run_cli(binary, config_dir, base_args(
            "user", "set-submission-enabled", "--body-json", '{"enabled": false}'
        ))
        assert proc3.returncode == 0, proc3.stderr
        assert server.last_request["json"] == {"enabled": False}, server.last_request["json"]

    def test_help_new_groups():
        for grp, expected in [
            ("homework", "homework submit"),
            ("permission", "permission role-create"),
            ("mod", "mod store-install"),
        ]:
            proc = run_cli(binary, config_dir, ["help", grp])
            assert proc.returncode == 0, f"{grp}: {proc.stderr}"
            assert expected in proc.stdout, proc.stdout

    def test_user_submission_switch():
        proc = run_cli(binary, config_dir, base_args("user", "submission-enabled"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "user submission-enabled")
        assert data["method"] == "GET" and data["path"].endswith("/users/submission-enabled"), data

        proc2 = run_cli(binary, config_dir, base_args("user", "set-submission-enabled", "--enabled", "false"))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "user set-submission-enabled")
        assert data2["method"] == "PUT" and data2["path"].endswith("/users/submission-enabled"), data2
        assert data2["json"] == {"enabled": False}, data2["json"]

    def test_homework_commands():
        proc = run_cli(binary, config_dir, base_args("homework", "submit", "--id", "3", "--qid", "12", "--answer", "A"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "homework submit")
        assert data["method"] == "POST" and data["path"].endswith("/homeworks/3/questions/12/submit"), data
        assert data["json"] == {"answer": "A"}, data["json"]

        proc2 = run_cli(binary, config_dir, base_args(
            "homework", "grade", "--id", "3", "--aid", "45", "--score", "8.5", "--comment", "good"
        ))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "homework grade")
        assert data2["method"] == "PUT" and data2["path"].endswith("/homeworks/3/answers/45/grade"), data2
        assert data2["json"] == {"score": 8.5, "comment": "good"}, data2["json"]

        proc3 = run_cli(binary, config_dir, base_args(
            "homework", "grading", "--id", "3", "--status", "all", "--limit", "50", "--offset", "10"
        ))
        assert proc3.returncode == 0, proc3.stderr
        data3 = parse_json(proc3, "homework grading")
        assert data3["method"] == "GET" and "/homeworks/3/grading?" in data3["path"], data3
        assert "status=all" in data3["path"] and "limit=50" in data3["path"] and "offset=10" in data3["path"], data3["path"]

        proc4 = run_cli(binary, config_dir, base_args(
            "homework", "visibility-set", "--id", "3", "--visibility", "groups", "--group-ids", "1,2"
        ))
        assert proc4.returncode == 0, proc4.stderr
        data4 = parse_json(proc4, "homework visibility-set")
        assert data4["method"] == "PUT" and data4["path"].endswith("/homeworks/3/visibility"), data4
        assert data4["json"] == {"visibility": "groups", "group_ids": [1, 2]}, data4["json"]

        proc5 = run_cli(binary, config_dir, base_args("homework", "export-csv", "--id", "3", "--scope", "all", "-o", "-"))
        assert proc5.returncode == 0, proc5.stderr
        assert server.last_request["method"] == "GET", server.last_request
        assert "/homeworks/3/export.csv?scope=all" in server.last_request["path"], server.last_request["path"]

    def test_permission_commands():
        proc = run_cli(binary, config_dir, base_args(
            "permission", "role-create", "--name", "TA", "--slug", "ta", "--priority", "30",
            "--permissions", "problem.create,homework.grade"
        ))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "permission role-create")
        assert data["method"] == "POST" and data["path"].endswith("/permissions/roles"), data
        assert data["json"] == {
            "name": "TA",
            "slug": "ta",
            "priority": 30,
            "permissions": ["problem.create", "homework.grade"],
        }, data["json"]

        proc2 = run_cli(binary, config_dir, base_args(
            "permission", "user-set", "--user-id", "7", "--role-id", "5",
            "--grants", "mod.store", "--denies", "problem.delete"
        ))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "permission user-set")
        assert data2["method"] == "PUT" and data2["path"].endswith("/permissions/users/7"), data2
        assert data2["json"] == {
            "role_id": 5,
            "grants": ["mod.store"],
            "denies": ["problem.delete"],
        }, data2["json"]

    def test_mod_commands():
        proc = run_cli(binary, config_dir, base_args("mod", "toggle", "--mod-id", "demo_mod", "--enabled", "true"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "mod toggle")
        assert data["method"] == "PUT" and data["path"].endswith("/mods/demo_mod/toggle"), data
        assert data["json"] == {"enabled": True}, data["json"]

        proc2 = run_cli(binary, config_dir, base_args("mod", "config", "--mod-id", "demo_mod", "--config", '{"limit":10}'))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "mod config")
        assert data2["method"] == "PUT" and data2["path"].endswith("/mods/demo_mod/config"), data2
        assert data2["json"] == {"config": {"limit": 10}}, data2["json"]

        proc3 = run_cli(binary, config_dir, base_args("mod", "delete", "--mod-id", "demo_mod", "--drop-tables", "true"))
        assert proc3.returncode == 0, proc3.stderr
        data3 = parse_json(proc3, "mod delete")
        assert data3["method"] == "DELETE" and "/mods/demo_mod?drop_tables=true" in data3["path"], data3

        proc4 = run_cli(binary, config_dir, base_args(
            "mod", "store-catalog", "--q", "hello", "--category", "tool", "--refresh", "true"
        ))
        assert proc4.returncode == 0, proc4.stderr
        data4 = parse_json(proc4, "mod store-catalog")
        assert data4["method"] == "GET" and "/mods/store/catalog?" in data4["path"], data4
        assert "q=hello" in data4["path"] and "category=tool" in data4["path"] and "refresh=true" in data4["path"], data4["path"]

        proc5 = run_cli(binary, config_dir, base_args(
            "mod", "store-install", "--mod-id", "demo_mod", "--source-id", "2", "--refresh", "true"
        ))
        assert proc5.returncode == 0, proc5.stderr
        data5 = parse_json(proc5, "mod store-install")
        assert data5["method"] == "POST" and data5["path"].endswith("/mods/store/install"), data5
        assert data5["json"] == {"modId": "demo_mod", "sourceId": 2, "refresh": True}, data5["json"]

        mod_file = os.path.join(config_dir, "demo.nmod")
        with open(mod_file, "wb") as handle:
            handle.write(b"PK\x03\x04demo-mod-bytes")
        proc6 = run_cli(binary, config_dir, base_args("mod", "upload", "--file", mod_file))
        assert proc6.returncode == 0, proc6.stderr
        assert server.last_request["method"] == "POST", server.last_request
        assert server.last_request["path"].endswith("/mods/upload"), server.last_request["path"]
        assert "multipart/form-data" in server.last_request["headers"].get("content-type", ""), server.last_request["headers"]
        assert 'name="file"; filename="demo.nmod"' in server.last_request["body"], server.last_request["body"]

    def test_problemset_camel_fields():
        proc = run_cli(binary, config_dir, base_args(
            "problemset", "set-problems", "--id", "7", "--problem-ids", "1,2,3"
        ))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "problemset set-problems")
        assert data["method"] == "PUT" and data["path"].endswith("/problem-sets/7/problems"), data
        assert data["json"] == {"problemIds": [1, 2, 3]}, data["json"]

        proc2 = run_cli(binary, config_dir, base_args(
            "problemset", "create", "--title", "Demo", "--problem-ids", "4,5"
        ))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "problemset create")
        assert data2["json"] == {"title": "Demo", "problemIds": [4, 5]}, data2["json"]

    def test_problem_file_io_and_submission_homework():
        proc = run_cli(binary, config_dir, base_args(
            "problem", "create", "--title", "FileIO", "--problem-type", "file_io",
            "--input-file", "calc.in", "--output-file", "calc.out", "--difficulty", "3", "--is-hidden", "true"
        ))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "problem create file_io")
        assert data["json"]["problem_type"] == "file_io", data["json"]
        assert data["json"]["input_file"] == "calc.in", data["json"]
        assert data["json"]["output_file"] == "calc.out", data["json"]
        assert data["json"]["difficulty"] == 3 and data["json"]["is_hidden"] is True, data["json"]

        proc2 = run_cli(binary, config_dir, base_args(
            "submission", "create", "--problem-id", "10", "--language", "cpp",
            "--source-code", "int main(){}", "--homework-id", "3", "--homework-question-id", "12"
        ))
        assert proc2.returncode == 0, proc2.stderr
        assert server.last_request["method"] == "POST" and server.last_request["path"].endswith("/submissions"), server.last_request
        assert server.last_request["json"]["homework_id"] == 3, server.last_request["json"]
        assert server.last_request["json"]["homework_question_id"] == 12, server.last_request["json"]

    def test_auth_header_fixes():
        proc = run_cli(binary, config_dir, base_args("ide", "review", "--language", "cpp", "--source-code", "int main(){}"))
        assert proc.returncode == 0, proc.stderr
        data = parse_json(proc, "ide review")
        assert data["headers"].get("authorization") == "Bearer demo-token", data["headers"]

        proc2 = run_cli(binary, config_dir, base_args("ide", "run-status", "--id", "42"))
        assert proc2.returncode == 0, proc2.stderr
        data2 = parse_json(proc2, "ide run-status")
        assert data2["headers"].get("authorization") == "Bearer demo-token", data2["headers"]

        proc3 = run_cli(binary, config_dir, base_args("upload", "get", "--filename", "note.txt", "-o", "-"))
        assert proc3.returncode == 0, proc3.stderr
        assert server.last_request["headers"].get("authorization") == "Bearer demo-token", server.last_request["headers"]

    def test_v130_commands():
        # help 列出新增分组 ai-settings / judge
        h = run_cli(binary, config_dir, ["--help"])
        assert h.returncode == 0, h.stderr
        assert "ai-settings" in h.stdout and "judge" in h.stdout, h.stdout

        # contest ai-summary
        c = run_cli(binary, config_dir, base_args("contest", "ai-summary", "--id", "5", "--max-tool-rounds", "6"))
        assert c.returncode == 0, c.stderr
        cd = parse_json(c, "contest ai-summary")
        assert cd["method"] == "POST" and cd["path"] == "/api/v1/contests/5/ai-summary", cd
        assert cd["json"]["max_tool_rounds"] == 6, cd["json"]

        # exam ai-summary
        e = run_cli(binary, config_dir, base_args("exam", "ai-summary", "--id", "7"))
        assert e.returncode == 0, e.stderr
        ed = parse_json(e, "exam ai-summary")
        assert ed["method"] == "POST" and ed["path"] == "/api/v1/exams/7/ai-summary", ed

        # mod mixins
        m = run_cli(binary, config_dir, base_args("mod", "mixins"))
        assert m.returncode == 0, m.stderr
        md = parse_json(m, "mod mixins")
        assert md["method"] == "GET" and md["path"] == "/api/v1/mods/mixins", md

        # ai-settings get & set
        ag = run_cli(binary, config_dir, base_args("ai-settings", "get", "--entity-type", "problem", "--entity-id", "12"))
        assert ag.returncode == 0, ag.stderr
        agd = parse_json(ag, "ai-settings get")
        assert agd["method"] == "GET" and agd["path"] == "/api/v1/ai-settings/problem/12", agd

        as_ = run_cli(binary, config_dir, base_args(
            "ai-settings", "set", "--entity-type", "exam", "--entity-id", "3",
            "--settings", '{"grading":{"enabled":false}}'
        ))
        assert as_.returncode == 0, as_.stderr
        asd = parse_json(as_, "ai-settings set")
        assert asd["method"] == "PUT" and asd["path"] == "/api/v1/ai-settings/exam/3", asd
        assert asd["json"]["settings"]["grading"]["enabled"] is False, asd["json"]

        # judge workers
        jw = run_cli(binary, config_dir, base_args("judge", "workers"))
        assert jw.returncode == 0, jw.stderr
        jwd = parse_json(jw, "judge workers")
        assert jwd["method"] == "GET" and jwd["path"] == "/api/v1/judge-worker/workers", jwd

    def test_human_output_mode():
        # --human 输出中文易读视图，而不是原始 JSON
        hp = run_cli(binary, config_dir, base_args("auth", "tokeninfo", "--human"))
        assert hp.returncode == 0, hp.stderr
        assert "【" in hp.stdout or "用户名" in hp.stdout or "角色" in hp.stdout, hp.stdout
        assert not hp.stdout.lstrip().startswith("{"), hp.stdout

        # --json 强制标准 JSON（即使加了其它参数）
        jp = run_cli(binary, config_dir, base_args("auth", "tokeninfo", "--json"))
        assert jp.returncode == 0, jp.stderr
        jd = parse_json(jp, "auth tokeninfo --json")
        assert jd["user"]["username"] == "tester", jd

    check("--version 输出版本号", test_version)
    check("help api 显示用法", test_help_api)
    check("auth tokeninfo 解析响应", test_tokeninfo)
    check("api GET 查询参数与鉴权", test_api_get_query)
    check("api POST 类型化字段", test_api_post_typed)
    check("api 自定义头与 --include", test_api_header_and_include)
    check("api --input 读取标准输入", test_api_stdin_body)
    check("api -f 类型化 / -F 字符串", test_api_field_short_flags)
    check("api --paginate 聚合多页", test_api_paginate)
    check("api --paginate 不分页只请求一次", test_api_paginate_single_page)
    check("api --jq 字段过滤与对象构造", test_api_jq)
    check("api --jq 作用于分页聚合结果", test_api_jq_with_paginate)
    check("--input 统一请求体入口（内联/文件/旧别名）", test_input_unified)
    check("api 404 错误处理", test_api_error)
    check("config path 输出配置目录", test_config_path)
    check("凭据加密存储与解密读取", test_credentials_encrypted)
    check("help 显示新增分组 homework/permission/mod", test_help_new_groups)
    check("user 代码提交总开关接口", test_user_submission_switch)
    check("homework 作业相关命令", test_homework_commands)
    check("permission 细化权限管理命令", test_permission_commands)
    check("mod 模组管理与商店命令", test_mod_commands)
    check("problemset 驼峰字段", test_problemset_camel_fields)
    check("problem 文件 IO 字段与 submission 作业字段", test_problem_file_io_and_submission_homework)
    check("ide/upload 鉴权头修复", test_auth_header_fixes)
    check("v1.4.0 新增命令（ai-summary/mixins/ai-settings/judge）", test_v130_commands)
    check("v1.5.0 --human 易读输出与 --json 兼容", test_human_output_mode)

    server.shutdown()

    if failures:
        print(f"\n{len(failures)} 项测试失败: {', '.join(failures)}")
        return 1
    print("\n全部测试通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
