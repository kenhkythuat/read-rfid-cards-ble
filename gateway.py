"""Quét sự kiện BLE và đọc trạng thái RFID qua GATT."""

from __future__ import annotations

import argparse
import asyncio
import csv
import getpass
import hmac
import math
import secrets
import time
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING
from uuid import UUID

if TYPE_CHECKING:
    from bleak.backends.device import BLEDevice
    from bleak.backends.scanner import AdvertisementData


SERVICE_UUID = "97d2a860-e4c3-4f85-a923-8a70e87a5701"
STATUS_UUID = "97d2a860-e4c3-4f85-a923-8a70e87a5702"
OTA_UUID = "97d2a860-e4c3-4f85-a923-8a70e87a5703"
WAKE, STATUS, SLEEP = 1, 2, 3
TYPES = {WAKE: "WAKE", STATUS: "STATUS", SLEEP: "SLEEP"}
STATES = {
    0: "SEARCHING",
    1: "PRESENT",
    2: "CHECKING_REMOVAL",
    3: "NO_CARD_TIMEOUT",
    4: "REMOVED",
    5: "READER_ERROR",
}


@dataclass(frozen=True)
class Packet:
    kind: int
    state: int
    misses: int
    session: int
    battery_mv: int | None
    battery_percent: int | None
    uid: str | None


def decode_payload(data: bytes) -> Packet:
    if len(data) < 10 or data[0] != 1:
        raise ValueError("Payload thiếu header hoặc sai phiên bản")

    kind, state, misses = data[1:4]
    percent, uid_len = data[8:10]
    if kind not in TYPES or state not in STATES or misses > 3:
        raise ValueError("Loại gói, trạng thái hoặc số lần hụt không hợp lệ")
    if uid_len not in (0, 4, 7, 10) or len(data) != 10 + uid_len:
        raise ValueError("Độ dài UID không hợp lệ")
    if (kind != STATUS and uid_len != 0) or (percent > 100 and percent != 0xFF):
        raise ValueError("UID hoặc phần trăm pin không hợp lệ")

    return Packet(
        kind=kind,
        state=state,
        misses=misses,
        session=int.from_bytes(data[4:6], "big"),
        battery_mv=int.from_bytes(data[6:8], "big") if percent != 0xFF else None,
        battery_percent=percent if percent != 0xFF else None,
        uid=data[10:].hex().upper() if uid_len else None,
    )


def decode_advertisement(data: bytes) -> Packet:
    wire_uuid = UUID(SERVICE_UUID).bytes[::-1]
    offset = 0
    while offset < len(data):
        length = data[offset]
        end = offset + 1 + length
        if length == 0 or end > len(data):
            break
        field = data[offset + 1:end]
        if field[0] == 0x21 and field[1:17] == wire_uuid:
            return decode_payload(field[17:])
        offset = end
    raise ValueError("Không tìm thấy Service Data của đầu đọc RFID")


def show_packet(
    address: str, packet: Packet, data: bytes, last_uid: str | None = None
) -> None:
    battery = (
        f"{packet.battery_mv / 1000:.3f} V ({packet.battery_percent}%)"
        if packet.battery_mv is not None
        else "lỗi ADC"
    )
    previous = f"  UID trước khi tháo={last_uid}" if last_uid else ""
    print(
        f"[{address}] {TYPES[packet.kind]} session={packet.session:04X} "
        f"state={STATES[packet.state]} misses={packet.misses} "
        f"uid={packet.uid or '-'} pin={battery}{previous}\n"
        f"  HEX {data.hex(' ').upper()}",
        flush=True,
    )


class Gateway:
    def __init__(self, address: str | None, interval: float, ota_key: bytes | None = None) -> None:
        self.address = address.upper() if address else None
        self.interval = interval
        self.ota_key = ota_key
        self.tasks: dict[str, asyncio.Task] = {}
        self.retry_after: dict[str, float] = {}
        self.events: dict[tuple[str, int], tuple[int, float]] = {}
        self.last_reads: dict[str, tuple[int, str]] = {}

    def on_advertisement(self, device: BLEDevice, adv: AdvertisementData) -> None:
        address = device.address.upper()
        if self.address and address != self.address:
            return

        raw_event = adv.service_data.get(SERVICE_UUID)
        if raw_event is not None:
            self.on_event(address, raw_event)
            return

        if SERVICE_UUID not in adv.service_uuids or address in self.tasks:
            return
        if time.monotonic() < self.retry_after.get(address, 0):
            return
        self.tasks[address] = asyncio.create_task(self.poll_status(device, address))

    def on_event(self, address: str, data: bytes) -> None:
        try:
            packet = decode_payload(data)
            if packet.kind not in (WAKE, SLEEP):
                raise ValueError("Loại gói quảng bá phải là WAKE hoặc SLEEP")
        except ValueError as exc:
            print(f"[{address}] Gói ADV lỗi: {exc}", flush=True)
            return

        key = (address, packet.kind)
        now = time.monotonic()
        previous = self.events.get(key)
        if previous and previous[0] == packet.session and now - previous[1] < 5:
            return
        self.events[key] = (packet.session, now)

        last_uid = None
        if packet.kind == WAKE:
            self.last_reads.pop(address, None)
            self.retry_after.pop(address, None)
        else:
            last_read = self.last_reads.pop(address, None)
            if packet.state == 4 and last_read and last_read[0] == packet.session:
                last_uid = last_read[1]
        show_packet(address, packet, data, last_uid)

    async def poll_status(self, device: BLEDevice, address: str) -> None:
        from bleak import BleakClient
        from bleak.exc import BleakError

        disconnected = asyncio.Event()

        def on_disconnect(_client: BleakClient) -> None:
            disconnected.set()

        try:
            async with BleakClient(device, disconnected_callback=on_disconnect, timeout=8) as client:
                print(f"[{address}] Đã kết nối GATT", flush=True)
                if self.ota_key is not None:
                    try:
                        request = await asyncio.wait_for(send_ota_request(client, self.ota_key), timeout=8)
                    except (BleakError, OSError, ValueError, asyncio.TimeoutError) as exc:
                        print(f"[{address}] OTA_CHECK bị từ chối hoặc lỗi: {exc or type(exc).__name__}", flush=True)
                    else:
                        print(f"[{address}] OTA_CHECK đã xếp hàng request={request}", flush=True)
                        self.ota_key = None
                while client.is_connected and not disconnected.is_set():
                    data = await asyncio.wait_for(client.read_gatt_char(STATUS_UUID), timeout=5)
                    try:
                        packet = decode_payload(data)
                        if packet.kind != STATUS:
                            raise ValueError("GATT Read phải trả gói STATUS")
                    except ValueError as exc:
                        print(f"[{address}] Phản hồi GATT lỗi: {exc}", flush=True)
                    else:
                        if packet.uid:
                            self.last_reads[address] = (packet.session, packet.uid)
                        show_packet(address, packet, data)
                    try:
                        await asyncio.wait_for(disconnected.wait(), timeout=self.interval)
                    except asyncio.TimeoutError:
                        pass
        except (BleakError, OSError, asyncio.TimeoutError) as exc:
            print(f"[{address}] Kết thúc kết nối GATT: {exc or type(exc).__name__}", flush=True)
        else:
            print(f"[{address}] Đã ngắt GATT, tiếp tục quét BLE", flush=True)
        finally:
            self.retry_after[address] = time.monotonic() + 1
            self.tasks.pop(address, None)

    async def run(self) -> None:
        from bleak import BleakScanner

        print("Đang quét BLE. Nhấn nút đánh thức ESP32. Ctrl+C để dừng.", flush=True)
        try:
            # WAKE/SLEEP use Service Data. Connectable packets list the UUID separately.
            async with BleakScanner(detection_callback=self.on_advertisement):
                await asyncio.Event().wait()
        finally:
            tasks = list(self.tasks.values())
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)


async def send_ota_request(client, key: bytes) -> str:
    nonce = bytes(await client.read_gatt_char(OTA_UUID))
    if len(nonce) != 16:
        raise ValueError("Nonce OTA phải có 16 byte")
    request_id = secrets.token_bytes(4)
    command = b"\x01\x01" + request_id
    tag = hmac.digest(key, nonce + command, "sha256")[:14]
    await client.write_gatt_char(OTA_UUID, command + tag, response=True)
    return request_id.hex().upper()


def load_ota_key(path: Path | None) -> bytes:
    if path is None:
        value = getpass.getpass("Khóa OTA (64 ký tự hex): ")
    else:
        with path.open(encoding="utf-8-sig", newline="") as source:
            records = [row for row in csv.DictReader(source) if row.get("key") == "gateway_key"]
        if len(records) != 1 or not records[0].get("value"):
            raise ValueError("File CSV phải có đúng một dòng gateway_key có giá trị")
        value = records[0]["value"]

    value = value.strip()
    if len(value) != 64 or any(char not in "0123456789abcdefABCDEF" for char in value):
        raise ValueError("Khóa OTA phải có đúng 64 ký tự hex")
    return bytes.fromhex(value)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--address", help="Chỉ theo dõi địa chỉ BLE chỉ định")
    parser.add_argument("--interval", type=float, default=5, help="Chu kỳ đọc GATT theo giây (mặc định 5)")
    parser.add_argument("--decode", metavar="HEX", help="Giải mã payload hoặc gói ADV thô từ log")
    parser.add_argument("--ota-check", action="store_true", help="Gửi một lệnh kiểm tra OTA tới --address")
    parser.add_argument("--ota-key-file", type=Path, metavar="CSV", help="Đọc khóa OTA từ file ota_keys.csv")
    args = parser.parse_args()
    if not math.isfinite(args.interval) or args.interval <= 0:
        parser.error("--interval phải là số dương hữu hạn")

    if args.ota_check and (not args.address or args.decode):
        parser.error('--ota-check cần --address và dùng trong chế độ quét BLE')
    if args.ota_key_file and not args.ota_check:
        parser.error("--ota-key-file cần --ota-check")

    if args.decode:
        try:
            data = bytes.fromhex(args.decode)
            packet = decode_payload(data) if data[:1] == b"\x01" else decode_advertisement(data)
        except ValueError as exc:
            parser.error(str(exc))
        show_packet("OFFLINE", packet, data)
        return 0

    try:
        from bleak.exc import BleakError
    except ModuleNotFoundError as exc:
        if exc.name != "bleak":
            raise
        parser.exit(1, "Cần cài Bleak bằng python -m pip install bleak\n")

    try:
        key = None
        if args.ota_check:
            try:
                key = load_ota_key(args.ota_key_file)
            except (OSError, csv.Error, UnicodeError):
                parser.error("Không đọc được file CSV chứa khóa OTA")
            except ValueError as exc:
                parser.error(str(exc))
        asyncio.run(Gateway(args.address, args.interval, key).run())
    except KeyboardInterrupt:
        print("Đã dừng gateway.")
    except (BleakError, OSError) as exc:
        parser.exit(1, f"Không thể quét BLE: {exc}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
