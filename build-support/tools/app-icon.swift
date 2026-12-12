// Draws assets/icon.png: a glider on a transparent 1024x1024 canvas, so the
// home screen's light or dark background shows through. Colours are mid-tone
// (teal -> blue -> violet in the glider's direction of travel) and the empty
// cells a translucent neutral grey, which reads on light and dark alike.
// Usage: swift build-support/tools/app-icon.swift assets/icon.png
import CoreGraphics
import Foundation
import ImageIO

let size = 1024.0
let space = CGColorSpace(name: CGColorSpace.sRGB)!
let ctx = CGContext(data: nil, width: Int(size), height: Int(size), bitsPerComponent: 8, bytesPerRow: 0, space: space,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
ctx.translateBy(x: 0, y: size); ctx.scaleBy(x: 1, y: -1)  // y grows downwards

func rgb(_ hex: UInt32, _ alpha: Double = 1) -> CGColor {
  CGColor(colorSpace: space, components: [Double(hex >> 16 & 255) / 255, Double(hex >> 8 & 255) / 255,
                                          Double(hex & 255) / 255, alpha])!
}
let cell = 214.0, gap = 38.0, radius = 58.0
let span = 3 * cell + 2 * gap, origin = (size - span) / 2
func rect(_ x: Int, _ y: Int) -> CGRect {
  CGRect(x: origin + Double(x) * (cell + gap), y: origin + Double(y) * (cell + gap), width: cell, height: cell)
}
func rounded(_ r: CGRect, _ radius: Double) -> CGPath {
  CGPath(roundedRect: r, cornerWidth: radius, cornerHeight: radius, transform: nil)
}
let alive = [(1, 0), (2, 1), (0, 2), (1, 2), (2, 2)]
let empty = [(0, 0), (2, 0), (0, 1), (1, 1)]

for (x, y) in empty {
  ctx.addPath(rounded(rect(x, y), radius)); ctx.setFillColor(rgb(0x8e8e93, 0.26)); ctx.fillPath()
}
let glider = CGMutablePath()
for (x, y) in alive { glider.addPath(rounded(rect(x, y), radius)) }

// A soft coloured glow below the live cells.
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -18), blur: 46, color: rgb(0x3b4fe0, 0.45))
ctx.addPath(glider); ctx.setFillColor(rgb(0x3b5be8)); ctx.fillPath()
ctx.restoreGState()

// One diagonal gradient across the glider, then light from above on each cell.
ctx.saveGState()
ctx.addPath(glider); ctx.clip()
let colours = CGGradient(colorsSpace: space, colors: [rgb(0x12b5a0), rgb(0x2f74f2), rgb(0x8a3ff0)] as CFArray,
                         locations: [0, 0.5, 1])!
ctx.drawLinearGradient(colours, start: CGPoint(x: origin + cell * 0.6, y: origin), end: CGPoint(x: origin + span, y: origin + span),
                       options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
let shine = CGGradient(colorsSpace: space, colors: [rgb(0xffffff, 0.22), rgb(0xffffff, 0)] as CFArray, locations: [0, 1])!
for (x, y) in alive {
  let r = rect(x, y)
  ctx.drawLinearGradient(shine, start: CGPoint(x: r.minX, y: r.minY), end: CGPoint(x: r.minX, y: r.maxY), options: [])
}
ctx.restoreGState()

// A thin bright rim along the upper half of each live cell.
for (x, y) in alive {
  let r = rect(x, y), width = 6.0
  ctx.saveGState()
  ctx.clip(to: CGRect(x: r.minX, y: r.minY, width: r.width, height: r.height / 2))
  ctx.addPath(rounded(r.insetBy(dx: width / 2, dy: width / 2), radius - width / 2))
  ctx.setStrokeColor(rgb(0xffffff, 0.22)); ctx.setLineWidth(width); ctx.strokePath()
  ctx.restoreGState()
}

let output = URL(fileURLWithPath: CommandLine.arguments[1])
guard let destination = CGImageDestinationCreateWithURL(output as CFURL, "public.png" as CFString, 1, nil),
      let image = ctx.makeImage() else { fatalError("cannot write \(output.path)") }
CGImageDestinationAddImage(destination, image, nil)
guard CGImageDestinationFinalize(destination) else { fatalError("cannot write \(output.path)") }
