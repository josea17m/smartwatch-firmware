// WatchLink: CoreBluetooth helper for the smartwatch firmware's open GATT service (see docs/BLE.md).
// One class: scan by service UUID, connect, discover, then async calls to push a notification, weather or time,
// and to read battery and steps. iOS 17+. Add NSBluetoothAlwaysUsageDescription to the app's Info.plist.
import CoreBluetooth
import Foundation

public enum WatchLinkError: Error {
    case bluetoothUnavailable, notConnected, timeout, characteristicMissing, payloadTooLarge, encoding
}

public struct WatchWeather: Codable {
    public var temp: Double, feels: Double, tmax: Double, tmin: Double   // degrees Fahrenheit
    public var wind: Double, uv: Double                                    // mph, index
    public var wcode: Int, humidity: Int, rainPct: Int                     // Open-Meteo weather code, %, %
    public var isDay: Bool
    public var sunrise: Int, sunset: Int                                   // minutes after local midnight
    public var utcOffset: Int                                              // seconds
    public var hours: [[Int]]                                              // [hour, tempF, code, rain%] x up to 12
    public var days: [[Int]]                                               // [weekday 0=Sun, hiF, loF, code, rain%] x up to 5
    public init(temp: Double, feels: Double, tmax: Double, tmin: Double, wind: Double = 0, uv: Double = 0, wcode: Int,
                humidity: Int = 0, rainPct: Int = 0, isDay: Bool = true, sunrise: Int = -1, sunset: Int = -1,
                utcOffset: Int = TimeZone.current.secondsFromGMT(), hours: [[Int]] = [], days: [[Int]] = []) {
        self.temp = temp; self.feels = feels; self.tmax = tmax; self.tmin = tmin; self.wind = wind; self.uv = uv
        self.wcode = wcode; self.humidity = humidity; self.rainPct = rainPct; self.isDay = isDay
        self.sunrise = sunrise; self.sunset = sunset; self.utcOffset = utcOffset; self.hours = hours; self.days = days
    }
}

public final class WatchLink: NSObject, ObservableObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    public static let service = CBUUID(string: "7e57a7c0-0001-4b1d-9a3c-5d2e8f10c4b7")
    static let notifUUID = CBUUID(string: "7e57a7c0-0002-4b1d-9a3c-5d2e8f10c4b7")
    static let weatherUUID = CBUUID(string: "7e57a7c0-0003-4b1d-9a3c-5d2e8f10c4b7")
    static let timeUUID = CBUUID(string: "7e57a7c0-0004-4b1d-9a3c-5d2e8f10c4b7")
    static let stepsUUID = CBUUID(string: "7e57a7c0-0005-4b1d-9a3c-5d2e8f10c4b7")
    static let cmdUUID = CBUUID(string: "7e57a7c0-0006-4b1d-9a3c-5d2e8f10c4b7")
    static let eventUUID = CBUUID(string: "7e57a7c0-0007-4b1d-9a3c-5d2e8f10c4b7")
    static let batteryService = CBUUID(string: "180F")
    static let batteryLevel = CBUUID(string: "2A19")

    @Published public private(set) var isReady = false          // connected and all characteristics discovered
    @Published public private(set) var batteryPercent: Int?     // updated by notifications
    @Published public private(set) var steps: Int?              // updated by notifications
    /// Events from the watch (JSON text), e.g. {"ev":"pong"}.
    public var onEvent: ((String) -> Void)?

    private var central: CBCentralManager!
    private var watch: CBPeripheral?
    private var chars: [CBUUID: CBCharacteristic] = [:]
    private var poweredOn: CheckedContinuation<Void, Never>?
    private var connecting: CheckedContinuation<Void, Error>?
    private var reading: [CBUUID: CheckedContinuation<Data, Error>] = [:]
    private var writing: CheckedContinuation<Void, Error>?

    public override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: nil)
    }

    // MARK: connect

    /// Scans for the watch service, connects and discovers. Throws `.timeout` if the watch is not found.
    public func connect(timeout: TimeInterval = 15) async throws {
        if isReady { return }
        if central.state != .poweredOn {
            await withCheckedContinuation { poweredOn = $0 }
            guard central.state == .poweredOn else { throw WatchLinkError.bluetoothUnavailable }
        }
        try await withThrowingTaskGroup(of: Void.self) { group in
            group.addTask { @MainActor [self] in
                try await withCheckedThrowingContinuation { cont in
                    connecting = cont
                    central.scanForPeripherals(withServices: [Self.service])
                }
            }
            group.addTask {
                try await Task.sleep(nanoseconds: UInt64(timeout * 1_000_000_000))
                throw WatchLinkError.timeout
            }
            do { try await group.next() } catch {
                central.stopScan()
                if let w = watch { central.cancelPeripheralConnection(w) }
                connecting = nil
                group.cancelAll()
                throw error
            }
            group.cancelAll()
        }
    }

    public func disconnect() { if let w = watch { central.cancelPeripheralConnection(w) } }

    // MARK: send

    /// Pushes a notification. `app` may be a bundle id ("net.whatsapp.WhatsApp") or a plain name. The whole JSON
    /// must stay under 512 bytes (long write); texts are truncated by the watch (title 63, body 239 bytes).
    public func sendNotification(app: String, title: String, body: String) async throws {
        let json = try JSONSerialization.data(withJSONObject: ["app": app, "title": title, "body": body])
        try await write(json, to: Self.notifUUID)
    }

    public func sendWeather(_ w: WatchWeather) async throws {
        try await write(try JSONEncoder().encode(w), to: Self.weatherUUID)
    }

    /// Sets the watch clock: unix epoch (UTC) + time zone offset in seconds, as 8 little-endian bytes.
    public func sendTime(_ date: Date = Date(), timeZone: TimeZone = .current) async throws {
        var d = Data()
        withUnsafeBytes(of: UInt32(date.timeIntervalSince1970).littleEndian) { d.append(contentsOf: $0) }
        withUnsafeBytes(of: Int32(timeZone.secondsFromGMT(for: date)).littleEndian) { d.append(contentsOf: $0) }
        try await write(d, to: Self.timeUUID)
    }

    /// Generic command, e.g. ["cmd": "ping"]. Answers arrive through `onEvent`.
    public func sendCommand(_ command: [String: Any]) async throws {
        try await write(try JSONSerialization.data(withJSONObject: command), to: Self.cmdUUID)
    }

    // MARK: read

    public func readBattery() async throws -> Int {
        let d = try await read(Self.batteryLevel)
        guard let b = d.first else { throw WatchLinkError.encoding }
        batteryPercent = Int(b)
        return Int(b)
    }

    public func readSteps() async throws -> Int {
        let d = try await read(Self.stepsUUID)
        guard d.count >= 4 else { throw WatchLinkError.encoding }
        let v = d.withUnsafeBytes { Int($0.loadUnaligned(as: UInt32.self).littleEndian) }
        steps = v
        return v
    }

    // MARK: plumbing

    private func write(_ data: Data, to uuid: CBUUID) async throws {
        guard isReady, let p = watch else { throw WatchLinkError.notConnected }
        guard let c = chars[uuid] else { throw WatchLinkError.characteristicMissing }
        guard data.count <= 512 else { throw WatchLinkError.payloadTooLarge }
        try await withCheckedThrowingContinuation { (cont: CheckedContinuation<Void, Error>) in
            writing = cont
            p.writeValue(data, for: c, type: .withResponse)   // long writes are split by CoreBluetooth
        }
    }

    private func read(_ uuid: CBUUID) async throws -> Data {
        guard isReady, let p = watch else { throw WatchLinkError.notConnected }
        guard let c = chars[uuid] else { throw WatchLinkError.characteristicMissing }
        return try await withCheckedThrowingContinuation { cont in
            reading[uuid] = cont
            p.readValue(for: c)
        }
    }

    public func centralManagerDidUpdateState(_ central: CBCentralManager) {
        if central.state != .unknown, let c = poweredOn { poweredOn = nil; c.resume() }
        if central.state != .poweredOn { isReady = false }
    }

    public func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                               advertisementData: [String: Any], rssi RSSI: NSNumber) {
        central.stopScan()
        watch = peripheral
        peripheral.delegate = self
        central.connect(peripheral)
    }

    public func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        peripheral.discoverServices([Self.service, Self.batteryService])
    }

    public func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        connecting?.resume(throwing: error ?? WatchLinkError.notConnected); connecting = nil
    }

    public func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        isReady = false
        chars = [:]
        connecting?.resume(throwing: error ?? WatchLinkError.notConnected); connecting = nil
        writing?.resume(throwing: error ?? WatchLinkError.notConnected); writing = nil
        for (_, c) in reading { c.resume(throwing: error ?? WatchLinkError.notConnected) }
        reading = [:]
    }

    public func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        for s in peripheral.services ?? [] { peripheral.discoverCharacteristics(nil, for: s) }
    }

    public func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for c in service.characteristics ?? [] {
            chars[c.uuid] = c
            if c.uuid == Self.stepsUUID || c.uuid == Self.eventUUID || c.uuid == Self.batteryLevel {
                peripheral.setNotifyValue(true, for: c)
            }
        }
        if chars[Self.notifUUID] != nil, chars[Self.batteryLevel] != nil, !isReady {
            isReady = true
            connecting?.resume(); connecting = nil
        }
    }

    public func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        if let cont = reading.removeValue(forKey: c.uuid) {
            if let e = error { cont.resume(throwing: e) } else { cont.resume(returning: c.value ?? Data()) }
        }
        guard error == nil, let v = c.value else { return }
        switch c.uuid {
        case Self.batteryLevel: batteryPercent = v.first.map(Int.init)
        case Self.stepsUUID where v.count >= 4: steps = v.withUnsafeBytes { Int($0.loadUnaligned(as: UInt32.self).littleEndian) }
        case Self.eventUUID: onEvent?(String(decoding: v, as: UTF8.self))
        default: break
        }
    }

    public func peripheral(_ peripheral: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        if let e = error { writing?.resume(throwing: e) } else { writing?.resume() }
        writing = nil
    }
}
