import Foundation
import CoreBluetooth
import Combine

enum Wood: Int, CaseIterable, Identifiable {
    case pine = 0, birch = 1, larch = 2
    var id: Int { rawValue }
    var title: String {
        switch self {
        case .pine: return "Сосна"
        case .birch: return "Берёза"
        case .larch: return "Лиственница"
        }
    }
}

enum MoistureStatus: Int {
    case idle = 0, dry = 2, airDry = 3, wet = 4, shortCircuit = 5, searching = 6
    var title: String {
        switch self {
        case .idle: return "Нажмите «Замерить»"
        case .dry: return "Сухое"
        case .airDry: return "Воздушно-сухое"
        case .wet: return "Сырое"
        case .shortCircuit: return "Замыкание"
        case .searching: return "Поиск контакта…"
        }
    }
}

enum ConnectionState {
    case bluetoothOff, scanning, connecting, connected, disconnected
    var title: String {
        switch self {
        case .bluetoothOff: return "Bluetooth выключен"
        case .scanning: return "Поиск влагомера…"
        case .connecting: return "Подключение…"
        case .connected: return "Подключено"
        case .disconnected: return "Отключено"
        }
    }
}

final class BLEManager: NSObject, ObservableObject {
    private let serviceUUID = CBUUID(string: "6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
    private let dataUUID    = CBUUID(string: "6E400003-B5A3-F393-E0A9-E50E24DCCA9E")
    private let woodUUID    = CBUUID(string: "6E400002-B5A3-F393-E0A9-E50E24DCCA9E")
    private let cmdUUID     = CBUUID(string: "6E400004-B5A3-F393-E0A9-E50E24DCCA9E")

    @Published var moisture: Double = 0
    @Published var temperature: Double = 20
    @Published var rawResistance: Double = -1
    @Published var wood: Wood = .pine
    @Published var status: MoistureStatus = .idle
    @Published var hasResult = false
    @Published var isMeasuring = false
    @Published var supportsMeasure = false
    @Published var isHolding = false
    @Published var supportsHold = false
    @Published var connection: ConnectionState = .scanning
    @Published var calibrationResistance: Double?
    @Published var calibrationTemperature: Double?
    @Published var calibrationWood: Wood?
    @Published var calibrationMessage = ""

    private var central: CBCentralManager!
    private var peripheral: CBPeripheral?
    private var woodChar: CBCharacteristic?
    private var cmdChar: CBCharacteristic?
    private var userDisconnected = false

    var canMeasure: Bool { connection == .connected && supportsMeasure && !isMeasuring && !isHolding }
    var canHold: Bool { connection == .connected && supportsMeasure && supportsHold }

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
    }

    func startScan() {
        guard central.state == .poweredOn else { return }
        userDisconnected = false
        connection = .scanning
        central.scanForPeripherals(withServices: [serviceUUID])
    }

    func disconnect() {
        userDisconnected = true
        central.stopScan()
        if let p = peripheral { central.cancelPeripheralConnection(p) }
        resetDeviceState()
        connection = .disconnected
    }

    private func resetDeviceState() {
        woodChar = nil; cmdChar = nil
        supportsMeasure = false; supportsHold = false
        isHolding = false; isMeasuring = false
        hasResult = false; status = .idle
    }

    private func writeCommand(_ data: Data) {
        guard let p = peripheral, let c = cmdChar else { return }
        p.writeValue(data, for: c, type: .withResponse)
    }

    func selectWood(_ w: Wood) {
        wood = w
        guard let p = peripheral, let c = woodChar else { return }
        p.writeValue(Data([UInt8(w.rawValue)]), for: c, type: .withResponse)
    }

    func startMeasurement() {
        guard canMeasure else { return }
        isMeasuring = true
        writeCommand(Data([1]))
    }

    func toggleHold() {
        guard canHold else { return }
        if isHolding {
            isHolding = false
            writeCommand(Data([0]))
        } else {
            isHolding = true
            isMeasuring = true
            writeCommand(Data([2]))
        }
    }

    func beginCalibration(for wood: Wood) {
        selectWood(wood)
        calibrationResistance = nil
        calibrationTemperature = nil
        calibrationWood = nil
        calibrationMessage = "Режим калибровки включён"
        writeCommand(Data([10]))
    }

    func captureCalibrationPoint() {
        calibrationResistance = nil
        calibrationTemperature = nil
        calibrationMessage = "Измеряем сопротивление… не двигай щупы"
        writeCommand(Data([11]))
    }

    func endCalibration() {
        writeCommand(Data([12]))
        calibrationMessage = "Режим калибровки завершён"
    }

    func saveCalibration(wood: Wood, a: Double, b: Double, c: Double = 0.0) {
        let command = String(format: "A,%d,%.6f,%.6f,%.6f", locale: Locale(identifier: "en_US_POSIX"), wood.rawValue, a, b, c)
        writeCommand(Data(command.utf8))
        calibrationMessage = "Коэффициенты для породы «\(wood.title)» отправлены прибору"
    }

    func resetCalibration(wood: Wood) {
        let command = String(format: "R,%d", locale: Locale(identifier: "en_US_POSIX"), wood.rawValue)
        writeCommand(Data(command.utf8))
        calibrationMessage = "Сброшена калибровка для породы «\(wood.title)»"
    }

    private func parse(_ data: Data) {
        guard let text = String(data: data, encoding: .utf8) else { return }
        if text.hasPrefix("CAL,") {
            let p = text.split(separator: ",")
            guard p.count >= 4,
                  let r = Double(p[1]), let t = Double(p[2]), let w = Int(p[3]) else { return }
            if r > 0 {
                calibrationResistance = r
                calibrationTemperature = t
                calibrationWood = Wood(rawValue: w)
                calibrationMessage = "Замер получен"
            } else {
                calibrationMessage = "Контакт не обнаружен. Проверь щупы и повтори."
            }
            return
        }
        let parts = text.split(separator: ",").map(String.init)
        guard parts.count >= 5,
              let m = Double(parts[0]), let t = Double(parts[1]),
              let w = Int(parts[2]), let s = Int(parts[3]), let r = Int(parts[4]) else { return }
        moisture = m
        temperature = t
        wood = Wood(rawValue: w) ?? .pine
        status = MoistureStatus(rawValue: s) ?? .idle
        hasResult = (r == 1)
        isMeasuring = parts.count >= 6 && parts[5] == "1"
        if parts.count >= 7 {
            supportsHold = true
            isHolding = parts[6] == "1"
        }
        if parts.count >= 8 { rawResistance = Double(parts[7]) ?? -1 }
    }
}

extension BLEManager: CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        if central.state == .poweredOn {
            if !userDisconnected { startScan() }
        } else { connection = .bluetoothOff }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        central.stopScan()
        self.peripheral = peripheral
        peripheral.delegate = self
        connection = .connecting
        central.connect(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        peripheral.discoverServices([serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        resetDeviceState()
        self.peripheral = nil
        if userDisconnected { connection = .disconnected } else { startScan() }
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        self.peripheral = nil
        if !userDisconnected { startScan() }
    }
}

extension BLEManager: CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let service = peripheral.services?.first(where: { $0.uuid == serviceUUID }) else { return }
        peripheral.discoverCharacteristics([dataUUID, woodUUID, cmdUUID], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for c in service.characteristics ?? [] {
            if c.uuid == dataUUID { peripheral.setNotifyValue(true, for: c) }
            if c.uuid == woodUUID { woodChar = c }
            if c.uuid == cmdUUID { cmdChar = c; supportsMeasure = true }
        }
        connection = .connected
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if characteristic.uuid == dataUUID, let data = characteristic.value { parse(data) }
    }
}
