Import("env")

from pathlib import Path
from SCons.Script import COMMAND_LINE_TARGETS


if "upload" in COMMAND_LINE_TARGETS:
    build_dir = Path(env.subst("$BUILD_DIR"))
    state_file = build_dir / "wifi-upload-reset-id"
    build_dir.mkdir(parents=True, exist_ok=True)

    try:
        reset_id = int(state_file.read_text(encoding="ascii").strip())
    except FileNotFoundError:
        reset_id = 0
    except ValueError as error:
        raise RuntimeError("Invalid Wi-Fi reset ID state file") from error

    reset_id = (reset_id + 1) & 0xFFFFFFFF
    if reset_id == 0:
        reset_id = 1

    try:
        state_file.write_text(f"{reset_id}\n", encoding="ascii")
    except OSError as error:
        raise RuntimeError("Could not save Wi-Fi reset ID for upload") from error

    env.Append(CPPDEFINES=[("WIFI_CREDENTIALS_RESET_ID", reset_id)])
    print(f"Wi-Fi credentials will reset once after upload (ID {reset_id}).")
