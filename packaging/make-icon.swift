// Draws the Markee app icon (a dark LED panel with a lit "M") as a 1024x1024 PNG.
// Usage: swift packaging/make-icon.swift out.png
import AppKit

let size = 1024.0
let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size), pixelsHigh: Int(size),
                           bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                           colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
let ctx = NSGraphicsContext.current!.cgContext

// Body on Apple's icon grid: 824pt squircle-ish rounded rect centred in 1024.
let body = CGRect(x: 100, y: 100, width: 824, height: 824)
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -12), blur: 28, color: NSColor(white: 0, alpha: 0.45).cgColor)
ctx.addPath(CGPath(roundedRect: body, cornerWidth: 185, cornerHeight: 185, transform: nil))
ctx.setFillColor(NSColor(calibratedRed: 0.16, green: 0.16, blue: 0.18, alpha: 1).cgColor)
ctx.fillPath()
ctx.restoreGState()

// Black LED panel inset in the case.
let panel = body.insetBy(dx: 70, dy: 70)
ctx.addPath(CGPath(roundedRect: panel, cornerWidth: 60, cornerHeight: 60, transform: nil))
ctx.setFillColor(NSColor.black.cgColor)
ctx.fillPath()

let glyph = [
    "#.......#",
    "##.....##",
    "#.#...#.#",
    "#..#.#..#",
    "#...#...#",
    "#.......#",
    "#.......#",
]
let cols = 11, rows = 9  // one dark LED margin around the glyph
let pitch = min(panel.width / Double(cols), panel.height / Double(rows))
let origin = CGPoint(x: panel.midX - pitch * Double(cols) / 2, y: panel.midY - pitch * Double(rows) / 2)
for r in 0..<rows {
    for c in 0..<cols {
        let gr = r - 1, gc = c - 1
        let lit = gr >= 0 && gr < glyph.count && gc >= 0 && gc < 9 &&
            Array(glyph[gr])[gc] == "#"
        // Top row is r == 0; CG origin is bottom-left.
        let center = CGPoint(x: origin.x + (Double(c) + 0.5) * pitch,
                             y: origin.y + (Double(rows - 1 - r) + 0.5) * pitch)
        let d = pitch * 0.72
        let dot = CGRect(x: center.x - d / 2, y: center.y - d / 2, width: d, height: d)
        if lit {
            let hue = 0.02 + 0.55 * Double(c) / Double(cols - 1)  // red -> cyan sweep
            let color = NSColor(calibratedHue: hue, saturation: 0.85, brightness: 1, alpha: 1).cgColor
            ctx.saveGState()
            ctx.setShadow(offset: .zero, blur: pitch * 0.5, color: color)
            ctx.setFillColor(color)
            ctx.fillEllipse(in: dot)
            ctx.restoreGState()
        } else {
            ctx.setFillColor(NSColor(white: 0.13, alpha: 1).cgColor)
            ctx.fillEllipse(in: dot)
        }
    }
}

NSGraphicsContext.current = nil
let out = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "icon.png"
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: out))
