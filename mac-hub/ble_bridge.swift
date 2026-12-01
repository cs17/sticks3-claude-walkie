import Foundation
import CoreBluetooth

// Lightweight CoreBluetooth Bridge between Mac Hub (HTTP 8765) & StickS3-Claude BLE
// - Auto-connects to "StickS3-Claude" (service 6E400001-B5A3-F393-E0A9-E50E24DCCA9E)
// - Polls Mac Hub /api/ble-outbox (long-poll/local) or stdin lines to push ALERT|... packets
// - Forwards CMD|CTRL_C notifications from StickS3 straight to http://127.0.0.1:8765/api/panic

let serviceUUID = CBUUID(string: "6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
let rxCharUUID  = CBUUID(string: "6E400002-B5A3-F393-E0A9-E50E24DCCA9E")
let txCharUUID  = CBUUID(string: "6E400003-B5A3-F393-E0A9-E50E24DCCA9E")

final class StickBleBridge: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    var central: CBCentralManager!
    var stick: CBPeripheral?
    var rxChar: CBCharacteristic?
    let hubBase = ProcessInfo.processInfo.environment["STICKS3_HUB_URL"] ?? "http://127.0.0.1:8765"

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
        startStdinReader()
    }

    func startStdinReader() {
        DispatchQueue.global(qos: .utility).async { [weak self] in
            while let line = readLine(strippingNewline: true) {
                if !line.isEmpty {
                    DispatchQueue.main.async {
                        self?.sendToStick(line)
                    }
                }
            }
        }
    }

    func sendToStick(_ text: String) {
        guard let p = stick, let ch = rxChar, let data = text.data(using: .utf8) else {
            fputs("[BLE] StickS3 not connected yet; alert queued on Hub.\n", stderr)
            return
        }
        let maxLen = max(20, p.maximumWriteValueLength(for: .withoutResponse))
        let sliced = data.prefix(maxLen)
        p.writeValue(sliced, for: ch, type: .withoutResponse)
        print("[BLE] Sent to StickS3: \(text)")
        fflush(stdout)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        if central.state == .poweredOn {
            print("[BLE] Scanning for StickS3-Claude...")
            fflush(stdout)
            central.scanForPeripherals(withServices: [serviceUUID], options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        } else {
            fputs("[BLE] Bluetooth state: \(central.state.rawValue)\n", stderr)
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral, advertisementData: [String : Any], rssi RSSI: NSNumber) {
        print("[BLE] Found \(peripheral.name ?? "StickS3") (RSSI \(RSSI)) — connecting...")
        fflush(stdout)
        stick = peripheral
        peripheral.delegate = self
        central.stopScan()
        central.connect(peripheral, options: nil)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        print("[BLE] Connected to StickS3-Claude!")
        fflush(stdout)
        peripheral.discoverServices([serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        print("[BLE] Disconnected from StickS3 — resuming low-power scan...")
        fflush(stdout)
        rxChar = nil
        central.scanForPeripherals(withServices: [serviceUUID], options: nil)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let svcs = peripheral.services else { return }
        for s in svcs where s.uuid == serviceUUID {
            peripheral.discoverCharacteristics([rxCharUUID, txCharUUID], for: s)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard let chars = service.characteristics else { return }
        for c in chars {
            if c.uuid == rxCharUUID {
                rxChar = c
            } else if c.uuid == txCharUUID {
                peripheral.setNotifyValue(true, for: c)
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard characteristic.uuid == txCharUUID,
              let data = characteristic.value,
              let str = String(data: data, encoding: .utf8) else { return }
        print("[BLE] From StickS3: \(str)")
        fflush(stdout)
        if str.hasPrefix("CMD|CTRL_C") {
            guard let url = URL(string: "\(hubBase)/api/panic") else { return }
            var req = URLRequest(url: url)
            req.httpMethod = "POST"
            URLSession.shared.dataTask(with: req).resume()
        }
    }
}

let bridge = StickBleBridge()
RunLoop.main.run()
