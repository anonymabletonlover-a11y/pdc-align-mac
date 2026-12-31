// Writes the layers of the app icon: swift icon.swift AppIcon.icon/Assets
// icon.sh turns them into app/Assets.car and app/AppIcon.icns.
import AppKit
import CoreText

let folder = URL(fileURLWithPath: CommandLine.arguments[1])

// The word as one outline, so that no font is needed to show it.
let font = NSFont.systemFont(ofSize: 400, weight: .black)
let line = CTLineCreateWithAttributedString(NSAttributedString(string: "PDC", attributes: [.font: font, .kern: 34]))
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

// Centred in a 1024 pt square, which macOS crops to its own icon shape.
let bounds = word.boundingBoxOfPath
let shift: CGFloat = 34
let scale = 790 / bounds.width
func write(_ name: String, _ colour: String, dx: CGFloat) throws {
    var place = CGAffineTransform(translationX: 512 + dx, y: 512).scaledBy(x: scale, y: -scale)
        .translatedBy(x: -bounds.midX, y: -bounds.midY)
    var data = ""
    func add(_ command: String, _ points: [CGPoint]) {
        data += command + points.map { String(format: "%.1f %.1f", $0.x, $0.y) }.joined(separator: " ")
    }
    word.normalized().copy(using: &place)!.applyWithBlock { item in
        let element = item.pointee, p = element.points
        switch element.type {
        case .moveToPoint: add("M", [p[0]])
        case .addLineToPoint: add("L", [p[0]])
        case .addQuadCurveToPoint: add("Q", [p[0], p[1]])
        case .addCurveToPoint: add("C", [p[0], p[1], p[2]])
        case .closeSubpath: data += "Z"
        @unknown default: break
        }
    }
    let svg = """
    <svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">\
    <path fill="\(colour)" d="\(data)"/></svg>

    """
    try svg.write(to: folder.appendingPathComponent(name), atomically: true, encoding: .utf8)
}
// The late copy behind the word is what the app corrects.
try write("late.svg", "#1F7A6B", dx: shift / 2)
try write("word.svg", "#7CF5D6", dx: -shift / 2)
