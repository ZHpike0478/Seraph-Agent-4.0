import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time


def main():
    executable = Path(sys.argv[1])
    mock = Path(__file__).with_name("mock_provider.py")
    with tempfile.TemporaryDirectory(prefix="hermes-cli-test-") as temp_dir:
        database = Path(temp_dir) / "state.db"
        server = subprocess.Popen(
            [sys.executable, str(mock)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            port = int(server.stdout.readline().strip())
            environment = os.environ.copy()
            environment.update(
                {
                    "HERMES_DB_PATH": str(database),
                }
            )
            blocked = subprocess.run(
                [str(executable), "--session", "integration"],
                input="/exit\n",
                text=True,
                capture_output=True,
                env=environment,
                timeout=10,
                check=False,
            )
            if (
                blocked.returncode == 0
                or "configure an LLM provider" not in blocked.stderr
            ):
                raise RuntimeError("CLI was usable before LLM provider setup")
            connection = sqlite3.connect(database)
            try:
                connection.execute(
                    "CREATE TABLE IF NOT EXISTS llm_provider_configuration ("
                    "id INTEGER PRIMARY KEY CHECK(id=1),"
                    "name TEXT NOT NULL,base_url TEXT NOT NULL,model TEXT NOT NULL,"
                    "encrypted_api_key BLOB,nonce BLOB,authentication_tag BLOB)"
                )
                connection.execute(
                    "INSERT INTO llm_provider_configuration "
                    "(id,name,base_url,model) VALUES (1,?,?,?)",
                    ("Mock", f"http://127.0.0.1:{port}/v1", "mock-model"),
                )
                connection.commit()
            finally:
                connection.close()
            first = subprocess.run(
                [str(executable), "--session", "integration"],
                input=(
                    "/status\n"
                    "/model alternate-model\n"
                    "use selected model\n"
                    "/model\n"
                    "/sessions\n"
                    "/new integration\n"
                    "/status\n"
                    "/new fresh-session\n"
                    "/status\n"
                    "/sessions\n"
                    "/resume integration\n"
                    "Remember this\n"
                    "/exit\n"
                ),
                text=True,
                capture_output=True,
                env=environment,
                timeout=10,
                check=False,
            )
            if first.returncode != 0:
                raise RuntimeError(
                    f"first run failed ({first.returncode}): "
                    f"{first.stdout!r} {first.stderr!r}"
                )
            if "Saved for this session." not in first.stdout:
                raise RuntimeError("first run did not print the streamed provider reply")
            for expected in (
                "Session: integration",
                "Model set to alternate-model.",
                "alternate model reply",
                "Current model: alternate-model",
                "Session already exists: integration",
                "Session: integration",
                "Session set to fresh-session.",
                "Session: fresh-session",
                "Resumed session integration.",
            ):
                if expected not in first.stdout:
                    raise RuntimeError(
                        f"session command missed {expected!r}: {first.stdout!r}"
                    )

            second = subprocess.run(
                [str(executable), "--session", "integration"],
                input="/model\nWhat did I ask?\n/exit\n",
                text=True,
                capture_output=True,
                env=environment,
                timeout=10,
                check=False,
            )
            if second.returncode != 0:
                raise RuntimeError(
                    f"second run failed ({second.returncode}): {second.stderr}"
                )
            if "You asked me to remember this." not in second.stdout:
                raise RuntimeError(
                    "second run did not load the persisted conversation: "
                    f"{second.stdout!r} {second.stderr!r}"
                )
            if "Current model: alternate-model" not in second.stdout:
                raise RuntimeError("selected model did not persist across restart")

            failed_request = subprocess.run(
                [str(executable), "--session", "integration"],
                input="trigger error\n/exit\n",
                text=True,
                capture_output=True,
                env=environment,
                timeout=10,
                check=False,
            )
            if failed_request.returncode != 0:
                raise RuntimeError(
                    f"interactive error handling exited unexpectedly: "
                    f"{failed_request.stderr!r}"
                )
            if "provider returned HTTP 503" not in failed_request.stdout:
                raise RuntimeError(
                    f"HTTP failure was not surfaced: {failed_request.stdout!r}"
                )
            print("CLI streaming and SQLite session resume passed")
        finally:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait(timeout=5)


if __name__ == "__main__":
    main()
