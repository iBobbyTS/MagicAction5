"""Local command transport shared by the two displays and the physical key."""
import os
import socket

SOCKET_NAME = "command.sock"


def open_command_socket(run_dir):
    path = os.path.join(run_dir, SOCKET_NAME)
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    control_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        control_sock.bind(path)
        os.chmod(path, 0o600)
        control_sock.setblocking(False)
    except OSError:
        control_sock.close()
        raise
    return control_sock


def receive_command(control_sock):
    try:
        payload, peer = control_sock.recvfrom(65)
    except BlockingIOError:
        return "", None
    if len(payload) > 64 or not payload.isascii():
        return "", None
    command = payload.decode("ascii").strip()
    wants_reply = command.startswith(("enable ", "interval-settings ", "video-color ", "bracket-enable ", "live-enable ",
                                      "fps-mode ", "photo-format ", "photo-hdr ", "heic-quality ", "raw-lossless ", "proxy-restore ", "proxy-record "))
    return command, peer if wants_reply else None


def send_command(run_dir, command):
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
        client.settimeout(0.25)
        client.sendto(command.encode("ascii"), os.path.join(run_dir, SOCKET_NAME))
