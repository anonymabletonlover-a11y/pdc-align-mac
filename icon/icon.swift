// Draws the app icon: swift icon.swift <output.png>
import AppKit
import CoreText

let arguments = CommandLine.arguments
let ink = NSColor(srgbRed: 0.04, green: 0.16, blue: 0.20, alpha: 1)
let late = NSColor(srgbRed: 0.24, green: 0.62, blue: 0.56, alpha: 1)

let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: 1024, pixelsHigh: 1024, bitsPerSample: 8,
                              samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                              colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: bitmap)
let context = NSGraphicsContext.current!.cgContext

// Apple's icon grid: an 824 pt tile with continuous corners in a 1024 pt canvas.
let layer = CALayer()
layer.frame = CGRect(x: 0, y: 0, width: 824, height: 824)
layer.cornerRadius = 185
layer.cornerCurve = .continuous
layer.masksToBounds = true
let gradient = CAGradientLayer()
gradient.frame = layer.bounds
gradient.colors = [NSColor(srgbRed: 0.36, green: 0.80, blue: 0.70, alpha: 1).cgColor,
                   NSColor(srgbRed: 0.62, green: 0.94, blue: 0.83, alpha: 1).cgColor]
layer.addSublayer(gradient)
context.saveGState()
context.translateBy(x: 100, y: 100)
layer.render(in: context)
context.restoreGState()

// The word as one outline, centred by its real bounds.
let font = NSFont.systemFont(ofSize: 400, weight: .heavy)
let line = CTLineCreateWithAttributedString(NSAttributedString(string: "PDC", attributes: [.font: font, .kern: -6]))
let word = CGMutablePath()
for run in CTLineGetGlyphRuns(line) as! [CTRun] {
    for index in 0..<CTRunGetGlyphCount(run) {
        var glyph = CGGlyph(), position = CGPoint.zero
        CTRunGetGlyphs(run, CFRange(location: index, length: 1), &glyph)
        CTRunGetPositions(run, CFRange(location: index, length: 1), &position)
        if let path = CTFontCreatePathForGlyph(font, glyph, nil) {
            word.addPath(path, transform: CGAffineTransform(translationX: position.x, y: position.y))
        }
    }
}
let bounds = word.boundingBoxOfPath
let shift: CGFloat = 40
let scale = 580 / bounds.width
func draw(_ colour: NSColor, dx: CGFloat) {
    context.saveGState()
    context.translateBy(x: 512 + dx, y: 512)
    context.scaleBy(x: scale, y: scale)
    context.translateBy(x: -bounds.midX, y: -bounds.midY)
    context.addPath(word)
    context.setFillColor(colour.cgColor)
    context.fillPath()
    context.restoreGState()
}
// The late copy behind the word is what the app corrects.
draw(late, dx: shift / 2)
draw(ink, dx: -shift / 2)
try bitmap.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: arguments[1]))
