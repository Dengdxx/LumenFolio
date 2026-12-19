"""微信开发者工具的本机 GATT 桥。仅转发 LumenFolio 的读写特征。"""
import asyncio
import json
import secrets
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from bleak import BleakClient, BleakScanner
from bleak.backends.device import BLEDevice

try:
    from winrt.windows.devices.bluetooth import BluetoothConnectionStatus, BluetoothLEDevice
    from winrt.windows.devices.enumeration import DeviceInformation
except ImportError:
    BluetoothConnectionStatus = None
    BluetoothLEDevice = None
    DeviceInformation = None

SERVICE = '9fa16700-7e6b-4d75-89c4-5c79b25eac01'
WRITE = '9fa16701-7e6b-4d75-89c4-5c79b25eac01'
READ = '9fa16702-7e6b-4d75-89c4-5c79b25eac01'
STATUS = '9fa16703-7e6b-4d75-89c4-5c79b25eac01'
HOST = '127.0.0.1'
PORT = 17863


async def _has_frame_service(address):
    """确认系统已连接设备确实暴露相框服务，不依赖广播名称。"""
    if not BluetoothLEDevice:
        return False
    try:
        addr_int = int(address.replace(':', ''), 16)
        dev = await BluetoothLEDevice.from_bluetooth_address_async(addr_int)
        if not dev:
            return False
        try:
            result = await asyncio.wait_for(dev.get_gatt_services_async(), timeout=2.0)
            services = getattr(result, 'services', result)
            return any(str(service.uuid).lower() == SERVICE for service in services)
        finally:
            dev.close()
    except Exception:
        return False


async def _find_os_connected(target_address=None, known_addresses=None):
    """查询 Windows 系统已维持连接的相框句柄，避免已连接停止广播后扫不到设备。"""
    if not BluetoothLEDevice or not BluetoothConnectionStatus:
        return {}
    found = {}
    if target_address:
        try:
            addr_int = int(target_address.replace(':', ''), 16)
            dev = await BluetoothLEDevice.from_bluetooth_address_async(addr_int)
            try:
                if dev and dev.connection_status == BluetoothConnectionStatus.CONNECTED:
                    found[target_address] = BLEDevice(target_address, dev.name or '相框', None)
            finally:
                if dev:
                    dev.close()
        except Exception:
            pass
        return found
    if not DeviceInformation:
        return found
    try:
        selector = BluetoothLEDevice.get_device_selector_from_connection_status(BluetoothConnectionStatus.CONNECTED)
        infos = await DeviceInformation.find_all_async_aqs_filter(selector)
        known = {address.lower() for address in (known_addresses or ())}
        candidates = []
        for info in infos:
            addr = info.id.rsplit('-', 1)[-1].lower()
            if len(addr) != 17 or ':' not in addr:
                continue
            candidates.append((addr, info.name or '相框'))
        unknown = [addr for addr, _ in candidates if addr not in known]
        results = await asyncio.gather(*(_has_frame_service(addr) for addr in unknown))
        matched = set(known) | {addr for addr, ok in zip(unknown, results) if ok}
        for addr, name in candidates:
            if addr in matched:
                found[addr] = BLEDevice(addr, name, None)
    except Exception:
        pass
    return found


class FrameBridge:
    def __init__(self):
        self.lock = asyncio.Lock()
        self.client = None
        self.session = ''
        self.changed = asyncio.Event()
        self.subscribed = False
        self.last_use = 0
        self.devices = {}
        self.reset_response = None
        self.unpair_task = None

    async def scan(self, target_address=None, timeout=10.0, force=False):
        found = dict(self.devices)
        if not force and target_address and target_address in found:
            return [{'deviceId': target_address, 'name': found[target_address].name or '相框'}]

        discovered = {}
        first_seen = asyncio.Event()
        target_seen = asyncio.Event()

        def on_detect(device, adv):
            addr = device.address.lower()
            uuids = [u.lower() for u in (adv.service_uuids or [])]
            if SERVICE not in uuids and addr != target_address:
                return
            discovered[addr] = device
            if not first_seen.is_set():
                first_seen.set()
            if target_address and addr == target_address and not target_seen.is_set():
                target_seen.set()

        # Windows WinRT 下在回调内按 SERVICE 过滤，避免构造函数 UUID 过滤漏掉广播包；发现后立即停止扫描。
        # 电池 1 秒广播下 Windows 偶现 7–8 秒空窗，给 10 秒上限兜底。
        async with BleakScanner(detection_callback=on_detect):
            if target_address:
                try:
                    await asyncio.wait_for(target_seen.wait(), timeout=timeout)
                except asyncio.TimeoutError:
                    pass
            else:
                try:
                    await asyncio.wait_for(first_seen.wait(), timeout=timeout)
                    await asyncio.sleep(0.45)
                except asyncio.TimeoutError:
                    pass

        if not discovered or (target_address and target_address not in discovered):
            discovered.update(await _find_os_connected(target_address, self.devices.keys()))
        self.devices = discovered
        addresses = set(self.devices)
        if self.client and self.client.is_connected:
            addresses.add(self.client.address.lower())
        return [{'deviceId': address,
                 'name': (self.devices.get(address).name if self.devices.get(address) else None) or '相框'}
                for address in sorted(addresses)]

    async def close(self):
        self.reset_response = None
        self.session = ''
        self.changed.set()
        self.subscribed = False
        client, self.client = self.client, None
        if client:
            try:
                await asyncio.wait_for(client.disconnect(), timeout=3)
            except Exception as exc:
                # Windows 在 USB 复位或失联后可能无法再释放旧句柄，仍须继续提供扫描服务。
                self.devices.pop(client.address.lower(), None)
                print(time.strftime('%H:%M:%S'), 'disconnect', type(exc).__name__, flush=True)

    def on_disconnect(self, client):
        if self.client is client:
            self.session = ''
            self.devices.pop(client.address.lower(), None)

    async def connect(self, address):
        if not self.client or not self.client.is_connected or self.client.address.lower() != address:
            await self.close()
            if address not in self.devices:
                await self.scan(target_address=address, timeout=10.0)
            # 电池 1 秒广播下 Windows WinRT 单次建连偶发卡满超时，用两次较短超时并重扫刷新句柄可显著提高首轮成功率。
            for attempt, timeout_s in enumerate((8, 10)):
                device = self.devices.get(address)
                if not device:
                    raise ValueError('未发现相框，请长按重刷键两秒再连接')
                self.client = BleakClient(device, pair=True, timeout=timeout_s,
                                          disconnected_callback=self.on_disconnect)
                try:
                    await self.client.connect()
                    service = self.client.services.get_service(SERVICE)
                    if not service:
                        raise ValueError('相框蓝牙当前被系统占线或加密通道异常，请在系统蓝牙中断开或移除旧相框设备后重试')
                    if not service.get_characteristic(WRITE) or not service.get_characteristic(READ):
                        raise ValueError('相框 GATT 服务不完整')
                    # Windows 可在加密完成前报告连接成功。新连接尚未 OPEN，此时读状态不消费业务报文。
                    await asyncio.wait_for(self.client.read_gatt_char(READ), timeout=2)
                    status = service.get_characteristic(STATUS)
                    if status:
                        try:
                            await asyncio.wait_for(self.client.start_notify(status, self.status_changed), timeout=2)
                            self.subscribed = True
                        except Exception as exc:
                            print("Status notification unavailable", type(exc).__name__, flush=True)
                    break
                except BaseException as exc:
                    await self.close()
                    if isinstance(exc, (asyncio.CancelledError, ValueError)) or attempt == 1:
                        self.devices.clear()
                        raise
                    print(time.strftime('%H:%M:%S'), 'GATT not ready, retry', type(exc).__name__, flush=True)
                    self.devices.pop(address, None)
                    await self.scan(target_address=address, timeout=6.0, force=True)
        if not self.client.is_connected:
            raise ValueError('蓝牙已断开。恢复出厂后请在系统蓝牙中忽略旧设备，再长按重刷键 2 秒重新配对')
        self.reset_response = None
        print('BLE status notifications:', self.subscribed, flush=True)
        self.session = secrets.token_hex(16)
        self.changed.set()
        self.changed = asyncio.Event()
        return {'session': self.session, 'mtu': self.client.mtu_size, 'canCheckConnection': True,
                'statusNotify': self.subscribed}

    def status_changed(self, sender, data):
        if data == b'\x01':
            self.changed.set()

    async def forget_reset_device(self, client):
        # 先让客户端取回成功回执并发出 CLOSE，再释放本机配对。
        await asyncio.sleep(0.5)
        async with self.lock:
            if self.client and self.client is not client and self.client.address == client.address:
                return
            try:
                await asyncio.wait_for(client.unpair(), timeout=5)
                print('factory reset: removed Windows pairing', flush=True)
            except Exception as exc:
                print('factory reset: remove pairing manually', type(exc).__name__, flush=True)
            finally:
                self.devices.pop(client.address.lower(), None)
                if self.client is client:
                    await self.close()

    def reset_confirmed(self, packet):
        # 只识别当前加密连接上恢复出厂请求的完整 HTTP 成功回执。
        if self.reset_response is None or not packet or packet[0] != 1:
            return False
        self.reset_response.extend(packet[1:])
        if len(self.reset_response) > 2048:
            self.reset_response = None
            return False
        headers, separator, body = self.reset_response.partition(b'\r\n\r\n')
        if not separator or not headers.startswith(b'HTTP/1.1 200 '):
            return False
        try:
            result = json.loads(body)
        except (ValueError, UnicodeError):
            return False
        return (isinstance(result, dict) and result.get('ok') is True and
                result.get('state') == 'rebooting' and 'components_preserved' in result)

    async def request(self, action, session, data):
        # 只读取当前桥会话，不排队等待 GATT；活跃会话的保活查询会刷新空闲期限。
        if action == '/events':
            if not self.session or session != self.session or not self.subscribed:
                raise ValueError('状态订阅已结束')
            self.last_use = time.monotonic()
            event = self.changed
            try:
                await asyncio.wait_for(event.wait(), timeout=20)
            except asyncio.TimeoutError:
                return {'changed': False}
            event.clear()
            return {'changed': session == self.session}
        if action == '/connected':
            connected = bool(self.client and self.session and session == self.session and self.client.is_connected)
            if connected:
                self.last_use = time.monotonic()
            return {'connected': connected}
        async with self.lock:
            self.last_use = time.monotonic()
            if action == '/scan':
                return await self.scan()
            if action == '/connect':
                return await self.connect(data.decode('ascii').lower())
            if not self.session or session != self.session or not self.client.is_connected:
                raise ValueError('蓝牙连接已断开，请重新连接')
            if action == '/close':
                await self.close()
            elif action == '/read':
                try:
                    packet = bytes(await self.client.read_gatt_char(READ))
                except Exception:
                    await self.close()
                    raise
                if self.reset_confirmed(packet):
                    self.reset_response = None
                    self.unpair_task = asyncio.create_task(self.forget_reset_device(self.client))
                return packet
            elif action == '/write' and data and data[0] in (1, 2, 3, 4, 5):
                await self.client.write_gatt_char(WRITE, data, response=data[0] != 4)
                if data[0] in (1, 3):
                    self.reset_response = None
                elif data.startswith(b'\x02POST /factory-reset HTTP/1.1\r\n'):
                    self.reset_response = bytearray()
                # Windows 首次连接可能先返回默认 MTU，收到 OPEN 确认后再取一次。
                if data[0] == 1:
                    return {'mtu': self.client.mtu_size}
            else:
                raise ValueError('无效的 GATT 操作')
            return {}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        # 只接受本机开发工具的自定义头，拒绝网页跨域和 DNS 重绑定。
        if self.headers.get('Host') != f'{HOST}:{PORT}' or self.headers.get('X-Lumen-Gatt') != '1':
            self.send_error(403)
            return
        try:
            size = int(self.headers.get('Content-Length', '0'))
        except ValueError:
            self.send_error(400)
            return
        if not 0 <= size <= 512:
            self.send_error(413)
            return
        data = self.rfile.read(size)
        start = time.monotonic()
        future = asyncio.run_coroutine_threadsafe(
            bridge.request(self.path, self.headers.get('X-Lumen-Session'), data), loop)
        try:
            result = future.result(timeout=35)
            status = 200
        except Exception as exc:
            future.cancel()
            status = 502
            message = '蓝牙操作超时，请检查配对窗口' if isinstance(exc, TimeoutError) else str(exc)
            result = {'error': message}
            print(type(exc).__name__, result['error'], flush=True)
        binary = isinstance(result, bytes)
        body = result if binary else json.dumps(result).encode()
        packet = data if self.path == '/write' else body if binary else b''
        print(time.strftime('%H:%M:%S'), self.path, status, 'op', packet[0] if packet else '-',
              'bytes', len(packet), 'ms', round((time.monotonic() - start) * 1000), flush=True)
        self.send_response(status)
        self.send_header('Content-Type', 'application/octet-stream' if binary else 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except ConnectionError:
            # 开发工具重编译时旧请求可能已关闭。
            self.close_connection = True


async def main():
    global loop, bridge
    loop = asyncio.get_running_loop()
    bridge = FrameBridge()
    with ThreadingHTTPServer((HOST, PORT), Handler) as server:
        print(f'Windows BLE bridge on {HOST}:{PORT}', flush=True)
        worker = loop.run_in_executor(None, server.serve_forever)
        try:
            while not worker.done():
                await asyncio.sleep(5)
                async with bridge.lock:
                    if bridge.client and time.monotonic() - bridge.last_use > 60:
                        await bridge.close()
        finally:
            server.shutdown()
            await bridge.close()


if __name__ == '__main__':
    asyncio.run(main())
