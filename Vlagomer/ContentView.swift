import SwiftUI

struct ContentView: View {
    @EnvironmentObject var ble: BLEManager
    @State private var showCalibration = false

    private var statusColor: Color {
        guard ble.hasResult else { return .gray }
        switch ble.status {
        case .dry: return .green
        case .airDry: return .orange
        case .wet, .shortCircuit: return .red
        default: return .gray
        }
    }

    var body: some View {
        VStack(spacing: 22) {
            HStack(spacing: 8) {
                Circle().fill(ble.connection == .connected ? .green :
                              (ble.connection == .disconnected ? .gray : .orange))
                    .frame(width: 10, height: 10)
                Text(ble.connection.title).font(.subheadline).foregroundStyle(.secondary)
                Spacer()
                if ble.connection == .connected {
                    Button("Отключиться") { ble.disconnect() }
                } else {
                    Button(ble.connection == .disconnected ? "Подключиться" : "Повторить") {
                        ble.startScan()
                    }
                }
            }

            VStack(spacing: 4) {
                Text("ВЛАЖНОСТЬ").font(.caption).tracking(2).foregroundStyle(.secondary)
                Text(ble.hasResult && ble.status != .searching
                     ? String(format: "%.1f", ble.moisture) : "--.-")
                    .font(.system(size: 82, weight: .bold, design: .rounded))
                    .monospacedDigit().minimumScaleFactor(0.5)
                Text("%").font(.title2).foregroundStyle(.secondary)
                ProgressView(value: min(max((ble.moisture - 7) / 28, 0), 1))
                    .tint(statusColor).opacity(ble.hasResult ? 1 : 0.2)
            }
            .padding(20).frame(maxWidth: .infinity)
            .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 24))

            Text(ble.hasResult ? ble.status.title : MoistureStatus.idle.title)
                .font(.headline).padding(.horizontal, 16).padding(.vertical, 8)
                .background(statusColor.opacity(0.18), in: Capsule())
                .foregroundStyle(statusColor)

            VStack(spacing: 8) {
                Button { ble.startMeasurement() } label: {
                    Label(ble.isMeasuring ? "Идёт замер…" : "Замерить",
                          systemImage: "waveform.path.ecg")
                        .font(.headline).frame(maxWidth: .infinity).padding(.vertical, 12)
                }
                .buttonStyle(.borderedProminent).disabled(!ble.canMeasure)

                Button { ble.toggleHold() } label: {
                    Label(ble.isHolding ? "Отпустить" : "Авто-зажим",
                          systemImage: ble.isHolding ? "hand.raised.slash.fill" : "hand.tap.fill")
                        .font(.headline).frame(maxWidth: .infinity).padding(.vertical, 12)
                }
                .buttonStyle(.borderedProminent).tint(ble.isHolding ? .red : .accentColor)
                .disabled(!ble.canHold)
            }

            HStack {
                Label("Температура", systemImage: "thermometer.medium")
                    .foregroundStyle(.secondary)
                Spacer()
                Text(ble.temperature < -100 ? "нет датчика" :
                     String(format: "%.1f °C", ble.temperature))
                    .font(.title3.weight(.semibold)).monospacedDigit()
            }
            .padding(14).background(.regularMaterial, in: RoundedRectangle(cornerRadius: 18))

            VStack(alignment: .leading, spacing: 8) {
                Text("Порода дерева").font(.caption).foregroundStyle(.secondary)
                Picker("Порода", selection: Binding(get: { ble.wood },
                                                   set: { ble.selectWood($0) })) {
                    ForEach(Wood.allCases) { Text($0.title).tag($0) }
                }.pickerStyle(.segmented).disabled(ble.connection != .connected)
            }

            Button {
                showCalibration = true
            } label: {
                Label("Калибровка прибора", systemImage: "slider.horizontal.3")
                    .frame(maxWidth: .infinity).padding(.vertical, 12)
            }
            .buttonStyle(.bordered)
            .disabled(ble.connection != .connected)

            Spacer(minLength: 0)
        }
        .padding(20)
        .sheet(isPresented: $showCalibration) {
            CalibrationView().environmentObject(ble)
        }
    }
}

private enum SampleStage: Int, CaseIterable, Identifiable {
    case wet = 0, normal = 1, dry = 2
    var id: Int { rawValue }
    var title: String {
        switch self {
        case .wet: return "Влажное"
        case .normal: return "Нормальное"
        case .dry: return "Сухое"
        }
    }
}

private struct CalibrationPoint: Identifiable {
    let id: Int
    var wood: Wood
    var stage: SampleStage
    var currentMass: Double?
    var dryMass: Double?
    var resistance: Double?
    var temperature: Double?
    var moisture: Double? {
        guard let m = currentMass, let d = dryMass, d > 0, m >= d else { return nil }
        return (m - d) / d * 100.0
    }
    var isComplete: Bool { moisture != nil && resistance != nil && temperature != nil }
}

private struct CalibrationView: View {
    @EnvironmentObject var ble: BLEManager
    @Environment(\.dismiss) private var dismiss
    @State private var selectedWood: Wood = .pine
    @State private var selectedStage: SampleStage = .wet
    @State private var currentMassText = ""
    @State private var dryMassText = ""
    @State private var points: [CalibrationPoint] = Wood.allCases.flatMap { wood in
        SampleStage.allCases.map { stage in
            CalibrationPoint(id: wood.rawValue * 3 + stage.rawValue,
                             wood: wood, stage: stage, currentMass: nil,
                             dryMass: nil, resistance: nil, temperature: nil)
        }
    }
    @State private var notice = "Для каждой породы сделай по одному замеру на каждой стадии."

    private var pointIndex: Int { selectedWood.rawValue * 3 + selectedStage.rawValue }
    private var currentPoint: CalibrationPoint { points[pointIndex] }
    private var savedCount: Int { points.filter(\.isComplete).count }

    var body: some View {
        NavigationStack {
            Form {
                Section("Порода и состояние образца") {
                    Picker("Порода", selection: $selectedWood) {
                        ForEach(Wood.allCases) { Text($0.title).tag($0) }
                    }
                    .onChange(of: selectedWood) { _, value in
                        ble.selectWood(value)
                        loadMasses()
                    }

                    Picker("Состояние", selection: $selectedStage) {
                        ForEach(SampleStage.allCases) { Text($0.title).tag($0) }
                    }
                    .onChange(of: selectedStage) { _, _ in loadMasses() }
                }

                Section("Взвешивание") {
                    HStack {
                        Text("Масса сейчас, г")
                        Spacer()
                        TextField("Например, 125", text: $currentMassText)
                            .keyboardType(.decimalPad).multilineTextAlignment(.trailing)
                            .frame(width: 120)
                    }
                    HStack {
                        Text("Масса после полной сушки, г")
                        Spacer()
                        TextField("Например, 100", text: $dryMassText)
                            .keyboardType(.decimalPad).multilineTextAlignment(.trailing)
                            .frame(width: 120)
                    }
                    Text("Влажность считается по сухой массе: (текущая масса − сухая масса) / сухая масса × 100%.")
                        .font(.caption).foregroundStyle(.secondary)
                }

                Section("Измерение") {
                    Button {
                        ble.captureCalibrationPoint()
                    } label: {
                        Label("Снять замер сопротивления", systemImage: "scope")
                    }
                    .disabled(ble.connection != .connected)

                    Text(ble.calibrationMessage.isEmpty ? notice : ble.calibrationMessage)
                        .font(.caption).foregroundStyle(.secondary)

                    if let r = ble.calibrationResistance, r > 0 {
                        LabeledContent("Сопротивление", value: resistanceText(r))
                    }
                    if let t = ble.calibrationTemperature {
                        LabeledContent("Температура", value: String(format: "%.1f °C", t))
                    }

                    Button("Сохранить эту точку") {
                        saveCurrentPoint()
                    }
                    .disabled(!((ble.calibrationResistance ?? -1) > 0) ||
                              Double(currentMassText.replacingOccurrences(of: ",", with: ".")) == nil ||
                              Double(dryMassText.replacingOccurrences(of: ",", with: ".")) == nil)
                }

                Section("Таблица калибровки · \(savedCount)/9") {
                    ForEach(Wood.allCases) { wood in
                        VStack(alignment: .leading, spacing: 5) {
                            Text(wood.title).font(.headline)
                            ForEach(SampleStage.allCases) { stage in
                                let p = points[wood.rawValue * 3 + stage.rawValue]
                                HStack {
                                    Text(stage.title).frame(width: 95, alignment: .leading)
                                    Spacer()
                                    if p.isComplete {
                                        Text(String(format: "%.1f%%", p.moisture ?? 0))
                                        Text(resistanceText(p.resistance ?? 0))
                                            .foregroundStyle(.secondary)
                                    } else {
                                        Text("нет данных").foregroundStyle(.secondary)
                                    }
                                }.font(.caption)
                            }
                        }.padding(.vertical, 3)
                    }
                }

                Section {
                    Button {
                        fitAndSave()
                    } label: {
                        Label("Рассчитать и записать коэффициенты", systemImage: "checkmark.seal")
                    }
                    .disabled(!Wood.allCases.allSatisfy { wood in
                        points.filter { $0.wood == wood && $0.isComplete }.count == 3
                    })
                    Text("Для каждой породы рассчитывается зависимость по трём точкам. Результат нужно проверить контрольными образцами.")
                        .font(.caption).foregroundStyle(.secondary)
                }
            }
            .navigationTitle("Калибровка")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .topBarLeading) {
                    Button("Готово") {
                        ble.endCalibration()
                        dismiss()
                    }
                }
            }
            .onAppear {
                ble.beginCalibration(for: selectedWood)
                loadMasses()
            }
            .onDisappear { ble.endCalibration() }
        }
    }

    private func loadMasses() {
        let p = points[pointIndex]
        currentMassText = p.currentMass.map { String($0) } ?? ""
        dryMassText = p.dryMass.map { String($0) } ?? ""
        ble.selectWood(selectedWood)
    }

    private func saveCurrentPoint() {
        guard let mass = Double(currentMassText.replacingOccurrences(of: ",", with: ".")),
              let dry = Double(dryMassText.replacingOccurrences(of: ",", with: ".")),
              mass >= dry, dry > 0,
              let r = ble.calibrationResistance, r > 0,
              let t = ble.calibrationTemperature else {
            notice = "Проверь массы: текущая должна быть не меньше сухой, сухая — больше нуля."
            return
        }
        points[pointIndex].currentMass = mass
        points[pointIndex].dryMass = dry
        points[pointIndex].resistance = r
        points[pointIndex].temperature = t
        notice = "Точка сохранена: \(selectedWood.title), \(selectedStage.title)."
    }

    private func fitAndSave() {
        for wood in Wood.allCases {
            let group = points.filter { $0.wood == wood && $0.isComplete }
            guard group.count == 3 else { continue }
            let xs = group.compactMap { p -> Double? in
                guard let r = p.resistance, r > 0 else { return nil }
                return log10(r / 1_000_000.0)
            }
            let ys = group.compactMap { p -> Double? in
                guard let w = p.moisture, let t = p.temperature else { return nil }
                return w + 0.1 * (t - 20.0)
            }
            guard xs.count == 3, ys.count == 3 else { continue }
            let meanX = xs.reduce(0, +) / 3.0
            let meanY = ys.reduce(0, +) / 3.0
            let denom = xs.reduce(0) { $0 + pow($1 - meanX, 2) }
            guard denom > 0.000001 else {
                notice = "Для \(wood.title) сопротивления слишком похожи. Повтори замеры на разных образцах."
                return
            }
            let slope = zip(xs, ys).reduce(0.0) { $0 + ($1.0 - meanX) * ($1.1 - meanY) } / denom
            let a = meanY - slope * meanX
            let b = -slope
            guard a.isFinite, b.isFinite, abs(a) <= 100, abs(b) <= 50 else {
                notice = "Получились подозрительные коэффициенты для \(wood.title). Проверь данные."
                return
            }
            ble.saveCalibration(wood: wood, a: a, b: b)
        }
        notice = "Коэффициенты отправлены в ESP32 и сохранены в памяти прибора."
    }

    private func resistanceText(_ r: Double) -> String {
        r >= 1_000_000 ? String(format: "%.2f МОм", r / 1_000_000) :
            String(format: "%.1f кОм", r / 1_000)
    }
}

#Preview {
    ContentView().environmentObject(BLEManager())
}
