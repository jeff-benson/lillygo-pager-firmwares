// Draws the app icon into an .iconset folder (run by build-app.sh, then iconutil makes the .icns).
import AppKit

let out = CommandLine.arguments[1]
try? FileManager.default.createDirectory(atPath: out, withIntermediateDirectories: true)

func draw(_ px: Int) -> Data {
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px, bitsPerSample: 8,
                               samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                               colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    let s = CGFloat(px)
    let inset = s * 0.09
    let body = NSRect(x: inset, y: inset, width: s - 2 * inset, height: s - 2 * inset)
    // dark rounded square (the AtomS3 body)
    let bg = NSBezierPath(roundedRect: body, xRadius: s * 0.2, yRadius: s * 0.2)
    NSGradient(starting: NSColor(calibratedWhite: 0.22, alpha: 1), ending: NSColor(calibratedWhite: 0.08, alpha: 1))!
        .draw(in: bg, angle: -90)
    // radio waves from a cyan LED
    let c = NSPoint(x: s * 0.5, y: s * 0.36)
    let cyan = NSColor(calibratedRed: 0.15, green: 0.9, blue: 1.0, alpha: 1)
    for (i, r) in [0.17, 0.29, 0.41].enumerated() {
        let arc = NSBezierPath()
        arc.appendArc(withCenter: c, radius: s * CGFloat(r), startAngle: 40, endAngle: 140)
        arc.lineWidth = s * 0.045
        arc.lineCapStyle = .round
        cyan.withAlphaComponent(1.0 - CGFloat(i) * 0.25).setStroke()
        arc.stroke()
    }
    let led = NSRect(x: c.x - s * 0.07, y: c.y - s * 0.07, width: s * 0.14, height: s * 0.14)
    NSGraphicsContext.current?.cgContext.setShadow(offset: .zero, blur: s * 0.08, color: cyan.cgColor)
    cyan.setFill()
    NSBezierPath(ovalIn: led).fill()
    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

for base in [16, 32, 128, 256, 512] {
    for scale in [1, 2] {
        let name = scale == 1 ? "icon_\(base)x\(base).png" : "icon_\(base)x\(base)@2x.png"
        try! draw(base * scale).write(to: URL(fileURLWithPath: out).appendingPathComponent(name))
    }
}
