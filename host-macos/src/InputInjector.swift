import Foundation
import CoreGraphics
import ApplicationServices
import Carbon
import IOKit.pwr_mgt

final class InputInjector: @unchecked Sendable {
    private static let touchSlopPt: CGFloat = 14.0
    private static let touchHoldDragMs: UInt64 = 280
    private static let touchLongPressMs: UInt64 = 550

    private enum TouchFallbackState {
        case idle
        case pending
        case scroll
        case leftDrag
        case rightClicked
    }

    private let lock = NSLock()
    private var leftDown = false
    private var rightDown = false
    private var middleDown = false
    private var touchState: TouchFallbackState = .idle
    private var touchGeneration: UInt64 = 0
    private var touchDownUptimeNs: UInt64 = 0
    private var touchStartPt: CGPoint = .zero
    private var touchPrevPt: CGPoint = .zero
    private var touchStartNormX: Float = 0
    private var touchStartNormY: Float = 0
    private var touchBounds: CGRect = .zero
    private var modifierFlags: CGEventFlags = []
    private var jisKanaToggleState = false

    private static let asciiMapLock = NSLock()
    private static var cachedAsciiKeyMap: [UInt16: (keyCode: CGKeyCode, shift: Bool)]?
    private static var observerRegistered = false
    private static var asciiMapWarming = false

    private static let userActivityLock = NSLock()
    private static var userActivityAssertionId: IOPMAssertionID = 0
    private static var lastUserActivityDeclareNs: UInt64 = 0
    private static let userActivityQueue = DispatchQueue(label: "com.desk2xr.useractivity", qos: .userInitiated)

    @discardableResult
    static func declareUserActivitySync(minIntervalMs: UInt64 = 0) -> Bool {
        let nowNs = DispatchTime.now().uptimeNanoseconds
        userActivityLock.lock()
        if minIntervalMs > 0 && lastUserActivityDeclareNs != 0 {
            let elapsedMs = nowNs >= lastUserActivityDeclareNs ? (nowNs - lastUserActivityDeclareNs) / 1_000_000 : 0
            if elapsedMs < minIntervalMs {
                userActivityLock.unlock()
                return false
            }
        }
        lastUserActivityDeclareNs = nowNs
        var aid = userActivityAssertionId
        userActivityLock.unlock()

        let rc = IOPMAssertionDeclareUserActivity(
            "Desk2XR Remote User Input" as CFString,
            kIOPMUserActiveLocal,
            &aid
        )
        guard rc == kIOReturnSuccess else {
            return false
        }
        userActivityLock.lock()
        userActivityAssertionId = aid
        userActivityLock.unlock()
        return true
    }

    static func declareUserActivityAsync(minIntervalMs: UInt64 = 2_000) {
        let nowNs = DispatchTime.now().uptimeNanoseconds
        userActivityLock.lock()
        if minIntervalMs > 0 && lastUserActivityDeclareNs != 0 {
            let elapsedMs = nowNs >= lastUserActivityDeclareNs ? (nowNs - lastUserActivityDeclareNs) / 1_000_000 : 0
            if elapsedMs < minIntervalMs {
                userActivityLock.unlock()
                return
            }
        }
        userActivityLock.unlock()
        userActivityQueue.async {
            _ = declareUserActivitySync(minIntervalMs: minIntervalMs)
        }
    }

    private static let staticUsAnsiMap: [UInt16: (keyCode: CGKeyCode, shift: Bool)] = [
        0x20: (0x31, false), // ' '
        0x21: (0x12, true),  // '!'
        0x22: (0x27, true),  // '"'
        0x23: (0x14, true),  // '#'
        0x24: (0x15, true),  // '$'
        0x25: (0x17, true),  // '%'
        0x26: (0x1A, true),  // '&'
        0x27: (0x27, false), // '\''
        0x28: (0x19, true),  // '('
        0x29: (0x1D, true),  // ')'
        0x2A: (0x1C, true),  // '*'
        0x2B: (0x18, true),  // '+'
        0x2C: (0x2B, false), // ','
        0x2D: (0x1B, false), // '-'
        0x2E: (0x2F, false), // '.'
        0x2F: (0x2C, false), // '/'
        0x30: (0x1D, false), // '0'
        0x31: (0x12, false), // '1'
        0x32: (0x13, false), // '2'
        0x33: (0x14, false), // '3'
        0x34: (0x15, false), // '4'
        0x35: (0x17, false), // '5'
        0x36: (0x16, false), // '6'
        0x37: (0x1A, false), // '7'
        0x38: (0x1C, false), // '8'
        0x39: (0x19, false), // '9'
        0x3A: (0x29, true),  // ':'
        0x3B: (0x29, false), // ';'
        0x3C: (0x2B, true),  // '<'
        0x3D: (0x18, false), // '='
        0x3E: (0x2F, true),  // '>'
        0x3F: (0x2C, true),  // '?'
        0x40: (0x13, true),  // '@'
        0x41: (0x00, true),  // 'A'
        0x42: (0x0B, true),  // 'B'
        0x43: (0x08, true),  // 'C'
        0x44: (0x02, true),  // 'D'
        0x45: (0x0E, true),  // 'E'
        0x46: (0x03, true),  // 'F'
        0x47: (0x05, true),  // 'G'
        0x48: (0x04, true),  // 'H'
        0x49: (0x22, true),  // 'I'
        0x4A: (0x26, true),  // 'J'
        0x4B: (0x28, true),  // 'K'
        0x4C: (0x25, true),  // 'L'
        0x4D: (0x2E, true),  // 'M'
        0x4E: (0x2D, true),  // 'N'
        0x4F: (0x1F, true),  // 'O'
        0x50: (0x23, true),  // 'P'
        0x51: (0x0C, true),  // 'Q'
        0x52: (0x0F, true),  // 'R'
        0x53: (0x01, true),  // 'S'
        0x54: (0x11, true),  // 'T'
        0x55: (0x20, true),  // 'U'
        0x56: (0x09, true),  // 'V'
        0x57: (0x0D, true),  // 'W'
        0x58: (0x07, true),  // 'X'
        0x59: (0x10, true),  // 'Y'
        0x5A: (0x06, true),  // 'Z'
        0x5B: (0x21, false), // '['
        0x5C: (0x2A, false), // '\\'
        0x5D: (0x1E, false), // ']'
        0x5E: (0x16, true),  // '^'
        0x5F: (0x1B, true),  // '_'
        0x60: (0x32, false), // '`'
        0x61: (0x00, false), // 'a'
        0x62: (0x0B, false), // 'b'
        0x63: (0x08, false), // 'c'
        0x64: (0x02, false), // 'd'
        0x65: (0x0E, false), // 'e'
        0x66: (0x03, false), // 'f'
        0x67: (0x05, false), // 'g'
        0x68: (0x04, false), // 'h'
        0x69: (0x22, false), // 'i'
        0x6A: (0x26, false), // 'j'
        0x6B: (0x28, false), // 'k'
        0x6C: (0x25, false), // 'l'
        0x6D: (0x2E, false), // 'm'
        0x6E: (0x2D, false), // 'n'
        0x6F: (0x1F, false), // 'o'
        0x70: (0x23, false), // 'p'
        0x71: (0x0C, false), // 'q'
        0x72: (0x0F, false), // 'r'
        0x73: (0x01, false), // 's'
        0x74: (0x11, false), // 't'
        0x75: (0x20, false), // 'u'
        0x76: (0x09, false), // 'v'
        0x77: (0x0D, false), // 'w'
        0x78: (0x07, false), // 'x'
        0x79: (0x10, false), // 'y'
        0x7A: (0x06, false), // 'z'
        0x7B: (0x21, true),  // '{'
        0x7C: (0x2A, true),  // '|'
        0x7D: (0x1E, true),  // '}'
        0x7E: (0x32, true),  // '~'
    ]

    init() {
        Self.warmAsciiKeyMapAsync()
    }

    private static func registerInputSourceObserverOnMain() {
        asciiMapLock.lock()
        let already = observerRegistered
        observerRegistered = true
        asciiMapLock.unlock()
        guard !already else { return }
        let name = Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String)
        DistributedNotificationCenter.default().addObserver(
            forName: name,
            object: nil,
            queue: .main
        ) { _ in
            Self.rebuildAsciiKeyMapOnMain()
        }
    }

    private static func rebuildAsciiKeyMapOnMain() {
        var map: [UInt16: (keyCode: CGKeyCode, shift: Bool)] = [:]
        if let src = TISCopyCurrentASCIICapableKeyboardLayoutInputSource()?.takeRetainedValue(),
           let dataPtr = TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData) {
            let cfData = Unmanaged<CFData>.fromOpaque(dataPtr).takeUnretainedValue()
            if let bytes = CFDataGetBytePtr(cfData) {
                let layout = UnsafeRawPointer(bytes).assumingMemoryBound(to: UCKeyboardLayout.self)
                let kbdType = UInt32(LMGetKbdType())
                var keyCodes: [UInt16] = Array(0x00...0x32)
                keyCodes.append(0x5D) // JIS Yen
                keyCodes.append(0x5E) // JIS Underscore
                for shift in [false, true] {
                    let modState: UInt32 = shift ? UInt32((shiftKey >> 8) & 0xFF) : 0
                    for kc in keyCodes {
                        var deadKeyState: UInt32 = 0
                        var chars = [UniChar](repeating: 0, count: 4)
                        var len = 0
                        let err = UCKeyTranslate(
                            layout,
                            kc,
                            UInt16(kUCKeyActionDown),
                            modState,
                            kbdType,
                            OptionBits(kUCKeyTranslateNoDeadKeysBit),
                            &deadKeyState,
                            4,
                            &len,
                            &chars
                        )
                        if err == noErr && len == 1 {
                            let u = chars[0]
                            if u >= 0x20 && u <= 0x7E && map[u] == nil {
                                map[u] = (CGKeyCode(kc), shift)
                            }
                        }
                    }
                }
            }
        }
        var merged = staticUsAnsiMap
        for (u, entry) in map {
            merged[u] = entry
        }
        asciiMapLock.lock()
        cachedAsciiKeyMap = merged
        asciiMapWarming = false
        asciiMapLock.unlock()
    }

    static func warmAsciiKeyMapAsync() {
        if Thread.isMainThread {
            registerInputSourceObserverOnMain()
            rebuildAsciiKeyMapOnMain()
            return
        }
        asciiMapLock.lock()
        let shouldDispatch = !asciiMapWarming
        if shouldDispatch { asciiMapWarming = true }
        asciiMapLock.unlock()
        guard shouldDispatch else { return }
        DispatchQueue.main.async {
            registerInputSourceObserverOnMain()
            rebuildAsciiKeyMapOnMain()
        }
    }

    static func lookupAsciiKey(_ unit: UInt16) -> (keyCode: CGKeyCode, shift: Bool)? {
        guard unit >= 0x20 && unit <= 0x7E else { return nil }
        asciiMapLock.lock()
        let cached = cachedAsciiKeyMap
        asciiMapLock.unlock()
        if let cached = cached {
            return cached[unit] ?? staticUsAnsiMap[unit]
        }
        if Thread.isMainThread {
            registerInputSourceObserverOnMain()
            rebuildAsciiKeyMapOnMain()
            asciiMapLock.lock()
            let rebuilt = cachedAsciiKeyMap
            asciiMapLock.unlock()
            return rebuilt?[unit] ?? staticUsAnsiMap[unit]
        }
        warmAsciiKeyMapAsync()
        return staticUsAnsiMap[unit]
    }

    func handlePacket(_ pkt: KdiPacket, displayBounds: CGRect, onRequestIdr: () -> Void) {
        switch pkt.cmd {
        case KdiCmd.requestIdr:
            onRequestIdr()
        case KdiCmd.mouseMove:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            injectMouseMove(normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.mouseDown:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            injectMouseButton(button: pkt.buttonOrDelta, isDown: true, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.mouseUp:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            injectMouseButton(button: pkt.buttonOrDelta, isDown: false, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.mouseWheel:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            injectWheel(delta: Int32(pkt.buttonOrDelta), horizontal: false, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.mouseHWheel:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            injectWheel(delta: Int32(pkt.buttonOrDelta), horizontal: true, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.touchDown:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            let touchSlot = Int(UInt16(bitPattern: pkt.buttonOrDelta) & 0xFF)
            handleTouchDown(slot: touchSlot, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.touchMove:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            let touchSlot = Int(UInt16(bitPattern: pkt.buttonOrDelta) & 0xFF)
            handleTouchMove(slot: touchSlot, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds)
        case KdiCmd.touchUp:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            let touchSlot = Int(UInt16(bitPattern: pkt.buttonOrDelta) & 0xFF)
            handleTouchEnd(slot: touchSlot, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds, canceled: false)
        case KdiCmd.touchCancel:
            let cancelAll = pkt.buttonOrDelta < 0
            let touchSlot = cancelAll ? 0 : Int(UInt16(bitPattern: pkt.buttonOrDelta) & 0xFF)
            handleTouchEnd(slot: touchSlot, normX: pkt.normX, normY: pkt.normY, bounds: displayBounds, canceled: true)
        case KdiCmd.keyEvent:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            let raw = UInt16(bitPattern: pkt.buttonOrDelta)
            let vk = raw & 0xFF
            let isDown = (raw & 0x0100) != 0
            let sc = (pkt.normX.isFinite && pkt.normX >= 1.0 && pkt.normX <= 255.0)
                ? UInt16(pkt.normX.rounded())
                : 0
            injectKeyEvent(vk: vk, scanCode: sc, isDown: isDown)
        case KdiCmd.unicodeChar:
            Self.declareUserActivityAsync(minIntervalMs: 2_000)
            let unit = UInt16(bitPattern: pkt.buttonOrDelta)
            injectUnicodeUnit(unit)
        case KdiCmd.windowFocus:
            break
        default:
            break
        }
    }

    func releaseAll() {
        lock.lock()
        let hadLeft = leftDown
        let hadRight = rightDown
        let hadMid = middleDown
        leftDown = false
        rightDown = false
        middleDown = false
        touchState = .idle
        touchGeneration &+= 1
        modifierFlags = []
        lock.unlock()

        let loc = CGEvent(source: nil)?.location ?? .zero
        if hadLeft {
            CGEvent(mouseEventSource: nil, mouseType: .leftMouseUp, mouseCursorPosition: loc, mouseButton: .left)?.post(tap: .cghidEventTap)
        }
        if hadRight {
            CGEvent(mouseEventSource: nil, mouseType: .rightMouseUp, mouseCursorPosition: loc, mouseButton: .right)?.post(tap: .cghidEventTap)
        }
        if hadMid {
            CGEvent(mouseEventSource: nil, mouseType: .otherMouseUp, mouseCursorPosition: loc, mouseButton: .center)?.post(tap: .cghidEventTap)
        }
    }

    private func pointForNorm(normX: Float, normY: Float, bounds: CGRect) -> CGPoint {
        let nx = max(0.0, min(1.0, Double(normX)))
        let ny = max(0.0, min(1.0, Double(normY)))
        let x = bounds.origin.x + nx * max(1.0, bounds.size.width - 1.0)
        let y = bounds.origin.y + ny * max(1.0, bounds.size.height - 1.0)
        return CGPoint(x: x, y: y)
    }

    func injectMouseMove(normX: Float, normY: Float, bounds: CGRect) {
        Self.declareUserActivityAsync(minIntervalMs: 2_000)
        let pt = pointForNorm(normX: normX, normY: normY, bounds: bounds)
        lock.lock()
        let eventType: CGEventType
        let button: CGMouseButton
        if leftDown {
            eventType = .leftMouseDragged
            button = .left
        } else if rightDown {
            eventType = .rightMouseDragged
            button = .right
        } else if middleDown {
            eventType = .otherMouseDragged
            button = .center
        } else {
            eventType = .mouseMoved
            button = .left
        }
        let mods = modifierFlags
        lock.unlock()

        if let ev = CGEvent(mouseEventSource: nil, mouseType: eventType, mouseCursorPosition: pt, mouseButton: button) {
            ev.flags = mods
            ev.post(tap: .cghidEventTap)
        }
    }

    private func injectMouseButton(button: Int16, isDown: Bool, normX: Float, normY: Float, bounds: CGRect) {
        let pt = pointForNorm(normX: normX, normY: normY, bounds: bounds)
        let eventType: CGEventType
        let cgBtn: CGMouseButton

        lock.lock()
        if button == 2 {
            rightDown = isDown
            eventType = isDown ? .rightMouseDown : .rightMouseUp
            cgBtn = .right
        } else if button == 3 {
            middleDown = isDown
            eventType = isDown ? .otherMouseDown : .otherMouseUp
            cgBtn = .center
        } else {
            leftDown = isDown
            eventType = isDown ? .leftMouseDown : .leftMouseUp
            cgBtn = .left
        }
        let mods = modifierFlags
        lock.unlock()

        if let ev = CGEvent(mouseEventSource: nil, mouseType: eventType, mouseCursorPosition: pt, mouseButton: cgBtn) {
            ev.flags = mods
            ev.post(tap: .cghidEventTap)
        }
    }

    private func injectWheel(delta: Int32, horizontal: Bool, normX: Float, normY: Float, bounds: CGRect) {
        let pt = pointForNorm(normX: normX, normY: normY, bounds: bounds)
        if let moveEv = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved, mouseCursorPosition: pt, mouseButton: .left) {
            moveEv.post(tap: .cghidEventTap)
        }
        // Windows WHEEL_DELTA is 120 per notch; scale to smooth macOS pixel/line ticks
        let scaled = Int32((Double(delta) / 120.0 * 4.0).rounded())
        let ticks = scaled != 0 ? scaled : (delta > 0 ? 1 : -1)
        let ev: CGEvent?
        if horizontal {
            ev = CGEvent(scrollWheelEvent2Source: nil, units: .line, wheelCount: 2, wheel1: 0, wheel2: -ticks, wheel3: 0)
        } else {
            ev = CGEvent(scrollWheelEvent2Source: nil, units: .line, wheelCount: 1, wheel1: ticks, wheel2: 0, wheel3: 0)
        }
        ev?.post(tap: .cghidEventTap)
    }

    private func handleTouchDown(slot: Int, normX: Float, normY: Float, bounds: CGRect) {
        guard slot == 0 else { return }
        let pt = pointForNorm(normX: normX, normY: normY, bounds: bounds)
        lock.lock()
        let hadLeftDrag = (touchState == .leftDrag)
        touchGeneration &+= 1
        let gen = touchGeneration
        touchState = .pending
        touchDownUptimeNs = DispatchTime.now().uptimeNanoseconds
        touchStartPt = pt
        touchPrevPt = pt
        touchStartNormX = normX
        touchStartNormY = normY
        touchBounds = bounds
        lock.unlock()

        if hadLeftDrag {
            injectMouseButton(button: 1, isDown: false, normX: normX, normY: normY, bounds: bounds)
        }
        injectMouseMove(normX: normX, normY: normY, bounds: bounds)

        DispatchQueue.global(qos: .userInteractive).asyncAfter(deadline: .now() + .milliseconds(Int(Self.touchLongPressMs))) { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            guard self.touchGeneration == gen && self.touchState == .pending else {
                self.lock.unlock()
                return
            }
            self.touchState = .rightClicked
            self.touchGeneration &+= 1
            let sx = self.touchStartNormX
            let sy = self.touchStartNormY
            let b = self.touchBounds
            self.lock.unlock()
            self.injectMouseButton(button: 2, isDown: true, normX: sx, normY: sy, bounds: b)
            self.injectMouseButton(button: 2, isDown: false, normX: sx, normY: sy, bounds: b)
        }
    }

    private func handleTouchMove(slot: Int, normX: Float, normY: Float, bounds: CGRect) {
        guard slot == 0 else { return }
        let pt = pointForNorm(normX: normX, normY: normY, bounds: bounds)
        let nowNs = DispatchTime.now().uptimeNanoseconds
        let slopSq: CGFloat = Self.touchSlopPt * Self.touchSlopPt

        lock.lock()
        switch touchState {
        case .idle, .rightClicked:
            lock.unlock()
            return
        case .pending:
            let dx: CGFloat = pt.x - touchStartPt.x
            let dy: CGFloat = pt.y - touchStartPt.y
            let distSq: CGFloat = dx * dx + dy * dy
            let elapsedMs: UInt64 = nowNs >= touchDownUptimeNs ? (nowNs - touchDownUptimeNs) / 1_000_000 : 0
            if elapsedMs >= Self.touchLongPressMs && distSq <= slopSq {
                touchState = .rightClicked
                touchGeneration &+= 1
                let sx = touchStartNormX
                let sy = touchStartNormY
                lock.unlock()
                injectMouseButton(button: 2, isDown: true, normX: sx, normY: sy, bounds: bounds)
                injectMouseButton(button: 2, isDown: false, normX: sx, normY: sy, bounds: bounds)
                return
            }
            if distSq > slopSq {
                if elapsedMs >= Self.touchHoldDragMs {
                    touchState = .leftDrag
                    touchGeneration &+= 1
                    let sx = touchStartNormX
                    let sy = touchStartNormY
                    lock.unlock()
                    injectMouseButton(button: 1, isDown: true, normX: sx, normY: sy, bounds: bounds)
                    injectMouseMove(normX: normX, normY: normY, bounds: bounds)
                    return
                } else {
                    touchState = .scroll
                    touchGeneration &+= 1
                    touchPrevPt = pt
                    lock.unlock()
                    return
                }
            }
            lock.unlock()
            return
        case .leftDrag:
            lock.unlock()
            injectMouseMove(normX: normX, normY: normY, bounds: bounds)
        case .scroll:
            let stepDx = Int32((pt.x - touchPrevPt.x).rounded())
            let stepDy = Int32((pt.y - touchPrevPt.y).rounded())
            if stepDx != 0 || stepDy != 0 {
                touchPrevPt = pt
            }
            lock.unlock()
            if stepDx != 0 || stepDy != 0 {
                let ev = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2, wheel1: stepDy, wheel2: stepDx, wheel3: 0)
                ev?.post(tap: .cghidEventTap)
            }
        }
    }

    private func handleTouchEnd(slot: Int, normX: Float, normY: Float, bounds: CGRect, canceled: Bool) {
        guard slot == 0 else { return }
        let nowNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let prevState = touchState
        let elapsedMs: UInt64 = nowNs >= touchDownUptimeNs ? (nowNs - touchDownUptimeNs) / 1_000_000 : 0
        let sx = touchStartNormX
        let sy = touchStartNormY
        touchState = .idle
        touchGeneration &+= 1
        lock.unlock()

        if canceled {
            if prevState == .leftDrag {
                injectMouseButton(button: 1, isDown: false, normX: normX, normY: normY, bounds: bounds)
            }
            return
        }

        switch prevState {
        case .pending:
            let btn: Int16 = (elapsedMs >= Self.touchLongPressMs) ? 2 : 1
            injectMouseButton(button: btn, isDown: true, normX: sx, normY: sy, bounds: bounds)
            injectMouseButton(button: btn, isDown: false, normX: sx, normY: sy, bounds: bounds)
        case .leftDrag:
            injectMouseButton(button: 1, isDown: false, normX: normX, normY: normY, bounds: bounds)
        case .idle, .scroll, .rightClicked:
            break
        }
    }

    private func injectKeyEvent(vk: UInt16, scanCode: UInt16 = 0, isDown: Bool) {
        if vk == 0xF3 || vk == 0xF4 || vk == 0x19 || (scanCode == 0x29 && vk >= 0xF0) {
            guard isDown else { return }
            lock.lock()
            jisKanaToggleState.toggle()
            let keyCode: CGKeyCode = jisKanaToggleState ? 0x68 : 0x66
            let mods = modifierFlags
            lock.unlock()
            if let downEv = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: true) {
                downEv.flags = mods
                downEv.post(tap: .cghidEventTap)
            }
            if let upEv = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: false) {
                upEv.flags = mods
                upEv.post(tap: .cghidEventTap)
            }
            return
        }

        guard let keyCode = Self.mapWindowsVkToMacKeyCode(vk, scanCode: scanCode) else { return }

        if isDown && keyCode == 0x24 && DisplayManager.shared.isScreenLocked() {
            if Self.declareUserActivitySync(minIntervalMs: 400) {
                usleep(30_000)
            }
        }

        lock.lock()
        switch vk {
        case 0x10, 0xA0, 0xA1: // Shift
            if isDown { modifierFlags.insert(.maskShift) } else { modifierFlags.remove(.maskShift) }
        case 0x11, 0xA2, 0xA3: // Control
            if isDown { modifierFlags.insert(.maskControl) } else { modifierFlags.remove(.maskControl) }
        case 0x12, 0xA4, 0xA5: // Alt / Option
            if isDown { modifierFlags.insert(.maskAlternate) } else { modifierFlags.remove(.maskAlternate) }
        case 0x5B, 0x5C: // Win -> Command
            if isDown { modifierFlags.insert(.maskCommand) } else { modifierFlags.remove(.maskCommand) }
        default:
            break
        }
        let mods = modifierFlags
        lock.unlock()

        if let ev = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: isDown) {
            ev.flags = mods
            ev.post(tap: .cghidEventTap)
        }
    }

    private func injectVirtualKeyTap(_ keyCode: CGKeyCode, shift: Bool) {
        let keyFlags: CGEventFlags = shift ? .maskShift : []
        if shift, let shiftDown = CGEvent(keyboardEventSource: nil, virtualKey: 0x38, keyDown: true) {
            shiftDown.type = .flagsChanged
            shiftDown.flags = .maskShift
            shiftDown.post(tap: .cghidEventTap)
            usleep(4_000)
        }
        if let down = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: true) {
            down.flags = keyFlags
            down.post(tap: .cghidEventTap)
        }
        usleep(4_000)
        if let up = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: false) {
            up.flags = keyFlags
            up.post(tap: .cghidEventTap)
        }
        if shift, let shiftUp = CGEvent(keyboardEventSource: nil, virtualKey: 0x38, keyDown: false) {
            usleep(4_000)
            shiftUp.type = .flagsChanged
            shiftUp.flags = []
            shiftUp.post(tap: .cghidEventTap)
        }
    }

    private func injectUnicodeUnit(_ unit: UInt16) {
        guard unit != 0 else { return }
        switch unit {
        case 0x0A, 0x0D:
            if DisplayManager.shared.isScreenLocked() {
                if Self.declareUserActivitySync(minIntervalMs: 400) {
                    usleep(30_000)
                }
            }
            injectVirtualKeyTap(0x24, shift: false)
            return
        case 0x09:
            injectVirtualKeyTap(0x30, shift: false)
            return
        case 0x08:
            injectVirtualKeyTap(0x33, shift: false)
            return
        default:
            break
        }
        if unit >= 0x20 && unit <= 0x7E && (DisplayManager.shared.isScreenLocked() || IsSecureEventInputEnabled()) {
            if DisplayManager.shared.isScreenLocked() {
                Self.declareUserActivityAsync(minIntervalMs: 1_000)
            }
            if let mapped = Self.lookupAsciiKey(unit) {
                injectVirtualKeyTap(mapped.keyCode, shift: mapped.shift)
                return
            }
        }
        var ch: UniChar = unit
        if let down = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: true) {
            down.keyboardSetUnicodeString(stringLength: 1, unicodeString: &ch)
            down.post(tap: .cghidEventTap)
        }
        if let up = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: false) {
            up.keyboardSetUnicodeString(stringLength: 1, unicodeString: &ch)
            up.post(tap: .cghidEventTap)
        }
    }

    static func mapWindowsVkToMacKeyCode(_ vk: UInt16, scanCode: UInt16 = 0) -> CGKeyCode? {
        switch vk {
        case 0x08: return 0x33 // Backspace -> Delete
        case 0x09: return 0x30 // Tab
        case 0x0D: return 0x24 // Return
        case 0x10, 0xA0: return 0x38 // LShift
        case 0xA1: return 0x3C // RShift
        case 0x11, 0xA2: return 0x3B // LControl
        case 0xA3: return 0x3E // RControl
        case 0x12, 0xA4: return 0x3A // LOption
        case 0xA5: return 0x3D // ROption
        case 0x14: return 0x39 // CapsLock
        case 0x1B: return 0x35 // Escape
        case 0x20: return 0x31 // Space
        case 0x21: return 0x74 // PageUp
        case 0x22: return 0x79 // PageDown
        case 0x23: return 0x77 // End
        case 0x24: return 0x73 // Home
        case 0x25: return 0x7B // Left
        case 0x26: return 0x7E // Up
        case 0x27: return 0x7C // Right
        case 0x28: return 0x7D // Down
        case 0x2E: return 0x75 // Forward Delete
        case 0x5B: return 0x37 // LWin -> LCommand
        case 0x5C: return 0x36 // RWin -> RCommand

        // 0-9
        case 0x30: return 0x1D
        case 0x31: return 0x12
        case 0x32: return 0x13
        case 0x33: return 0x14
        case 0x34: return 0x15
        case 0x35: return 0x17
        case 0x36: return 0x16
        case 0x37: return 0x1A
        case 0x38: return 0x1C
        case 0x39: return 0x19

        // A-Z
        case 0x41: return 0x00 // A
        case 0x42: return 0x0B // B
        case 0x43: return 0x08 // C
        case 0x44: return 0x02 // D
        case 0x45: return 0x0E // E
        case 0x46: return 0x03 // F
        case 0x47: return 0x05 // G
        case 0x48: return 0x04 // H
        case 0x49: return 0x22 // I
        case 0x4A: return 0x26 // J
        case 0x4B: return 0x28 // K
        case 0x4C: return 0x25 // L
        case 0x4D: return 0x2E // M
        case 0x4E: return 0x2D // N
        case 0x4F: return 0x1F // O
        case 0x50: return 0x23 // P
        case 0x51: return 0x0C // Q
        case 0x52: return 0x0F // R
        case 0x53: return 0x01 // S
        case 0x54: return 0x11 // T
        case 0x55: return 0x20 // U
        case 0x56: return 0x09 // V
        case 0x57: return 0x0D // W
        case 0x58: return 0x07 // X
        case 0x59: return 0x10 // Y
        case 0x5A: return 0x06 // Z

        // Function keys
        case 0x70: return 0x7A // F1
        case 0x71: return 0x78 // F2
        case 0x72: return 0x63 // F3
        case 0x73: return 0x76 // F4
        case 0x74: return 0x60 // F5
        case 0x75: return 0x61 // F6
        case 0x76: return 0x62 // F7
        case 0x77: return 0x64 // F8
        case 0x78: return 0x65 // F9
        case 0x79: return 0x6D // F10
        case 0x7A: return 0x67 // F11
        case 0x7B: return 0x6F // F12

        // Punctuation (US layout base)
        case 0xBA: return 0x29 // ;
        case 0xBB: return 0x18 // =
        case 0xBC: return 0x2B // ,
        case 0xBD: return 0x1B // -
        case 0xBE: return 0x2F // .
        case 0xBF: return 0x2C // /
        case 0xC0: return 0x32 // `
        case 0xDB: return 0x21 // [
        case 0xDC: return (scanCode == 0x7D) ? 0x5D : 0x2A // JIS Yen vs Backslash
        case 0xDD: return 0x1E // ]
        case 0xDE: return 0x27 // '
        case 0xE2: return 0x5E // JIS Underscore (Ro)

        // Numpad
        case 0x60: return 0x52 // KP_0
        case 0x61: return 0x53 // KP_1
        case 0x62: return 0x54 // KP_2
        case 0x63: return 0x55 // KP_3
        case 0x64: return 0x56 // KP_4
        case 0x65: return 0x57 // KP_5
        case 0x66: return 0x58 // KP_6
        case 0x67: return 0x59 // KP_7
        case 0x68: return 0x5B // KP_8
        case 0x69: return 0x5C // KP_9
        case 0x6A: return 0x43 // KP_Multiply
        case 0x6B: return 0x45 // KP_Add
        case 0x6D: return 0x4E // KP_Subtract
        case 0x6E: return 0x41 // KP_Decimal
        case 0x6F: return 0x4B // KP_Divide
        case 0x90: return 0x47 // NumLock -> Clear

        // Extended / misc keys
        case 0x2D: return 0x72 // Insert / Help
        case 0x2C: return 0x69 // PrintScreen -> F13
        case 0x91: return 0x6B // ScrollLock -> F14
        case 0x13: return 0x71 // Pause -> F15
        case 0x5D: return 0x6E // ContextMenu

        // JIS Eisu / Kana / Henkan / Muhenkan
        case 0x15, 0x16, 0x1C, 0xF2: return 0x68 // JIS Kana / Henkan
        case 0x1A, 0x1D, 0xF0: return 0x66       // JIS Eisu / Muhenkan
        default: return nil
        }
    }
}
