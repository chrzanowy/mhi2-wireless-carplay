// SPDX-License-Identifier: GPL-3.0-or-later
// Draws the CarPlay OEM icon (our own artwork, no brand marks) as PNG files: swift tools/icon/oem_icon.swift OUTDIR
// card/assets/oem-icon.png is the 80 px output (the phone scales it): airplayd sends it inside the /info answer, which has to fit
// its 16 KB buffer; the 180 px PNG (18.8 KB) made /info fail and the phone left every session (car visit 2026-12-11).
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let out = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "."

func save(_ ctx: CGContext, _ name: String) {
    let img = ctx.makeImage()!
    let url = URL(fileURLWithPath: out).appendingPathComponent(name) as CFURL
    let d = CGImageDestinationCreateWithURL(url, UTType.png.identifier as CFString, 1, nil)!
    CGImageDestinationAddImage(d, img, nil)
    CGImageDestinationFinalize(d)
}

func makeCtx(_ px: Int) -> CGContext {
    let c = CGContext(data: nil, width: px, height: px, bitsPerComponent: 8, bytesPerRow: 0,
                      space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    c.scaleBy(x: CGFloat(px) / 120, y: CGFloat(px) / 120)   // draw in a 120 x 120 design space
    c.translateBy(x: 0, y: 120); c.scaleBy(x: 1, y: -1)      // y down
    return c
}

func rgb(_ r: CGFloat, _ g: CGFloat, _ b: CGFloat, _ a: CGFloat = 1) -> CGColor { CGColor(srgbRed: r / 255, green: g / 255, blue: b / 255, alpha: a) }

func background(_ c: CGContext, _ top: CGColor, _ bottom: CGColor) {
    // rounded corners (user 2026-12-09), the iOS app icon proportion (radius ~22 % of the side); outside stays transparent
    c.addPath(CGPath(roundedRect: CGRect(x: 0, y: 0, width: 120, height: 120), cornerWidth: 26.5, cornerHeight: 26.5, transform: nil))
    c.clip()
    let g = CGGradient(colorsSpace: CGColorSpace(name: CGColorSpace.sRGB)!, colors: [top, bottom] as CFArray, locations: [0, 1])!
    c.drawLinearGradient(g, start: CGPoint(x: 60, y: 0), end: CGPoint(x: 60, y: 120), options: [])
}

// Front view of a generic car, centred at cx, top of the roof at y0, width w.
func carFront(_ c: CGContext, cx: CGFloat, y0: CGFloat, w: CGFloat, body: CGColor, cut: CGColor) {
    let s = w / 76
    func p(_ x: CGFloat, _ y: CGFloat) -> CGPoint { CGPoint(x: cx + x * s, y: y0 + y * s) }
    // body: roof, windscreen pillars, wide lower body
    let b = CGMutablePath()
    b.move(to: p(-22, 0))
    b.addLine(to: p(22, 0))
    b.addQuadCurve(to: p(27, 4), control: p(26, 0))
    b.addLine(to: p(32, 18))
    b.addQuadCurve(to: p(38, 24), control: p(38, 18))
    b.addLine(to: p(38, 40))
    b.addQuadCurve(to: p(35, 43), control: p(38, 43))
    b.addLine(to: p(-35, 43))
    b.addQuadCurve(to: p(-38, 40), control: p(-38, 43))
    b.addLine(to: p(-38, 24))
    b.addQuadCurve(to: p(-32, 18), control: p(-38, 18))
    b.addLine(to: p(-27, 4))
    b.addQuadCurve(to: p(-22, 0), control: p(-26, 0))
    b.closeSubpath()
    c.addPath(b); c.setFillColor(body); c.fillPath()
    // wheels below the body
    c.setFillColor(body)
    c.addPath(CGPath(roundedRect: CGRect(x: cx - 34 * s, y: y0 + 40 * s, width: 12 * s, height: 10 * s), cornerWidth: 3 * s, cornerHeight: 3 * s, transform: nil))
    c.addPath(CGPath(roundedRect: CGRect(x: cx + 22 * s, y: y0 + 40 * s, width: 12 * s, height: 10 * s), cornerWidth: 3 * s, cornerHeight: 3 * s, transform: nil))
    c.fillPath()
    // windscreen
    let ws = CGMutablePath()
    ws.move(to: p(-20, 5)); ws.addLine(to: p(20, 5)); ws.addLine(to: p(26, 18)); ws.addLine(to: p(-26, 18)); ws.closeSubpath()
    c.addPath(ws); c.setFillColor(cut); c.fillPath()
    // headlights and grille
    c.addPath(CGPath(roundedRect: CGRect(x: cx - 33 * s, y: y0 + 25 * s, width: 13 * s, height: 6 * s), cornerWidth: 3 * s, cornerHeight: 3 * s, transform: nil))
    c.addPath(CGPath(roundedRect: CGRect(x: cx + 20 * s, y: y0 + 25 * s, width: 13 * s, height: 6 * s), cornerWidth: 3 * s, cornerHeight: 3 * s, transform: nil))
    c.addPath(CGPath(roundedRect: CGRect(x: cx - 14 * s, y: y0 + 33 * s, width: 28 * s, height: 4 * s), cornerWidth: 2 * s, cornerHeight: 2 * s, transform: nil))
    c.fillPath()
}

// Wi-Fi arcs centred at (cx, cy), opening upwards.
func waves(_ c: CGContext, cx: CGFloat, cy: CGFloat, r: CGFloat, color: CGColor, n: Int = 3) {
    c.setStrokeColor(color); c.setLineCap(.round); c.setLineWidth(r * 0.16)
    for i in 1...n {
        let rr = r * CGFloat(i) / CGFloat(n)
        c.addArc(center: CGPoint(x: cx, y: cy), radius: rr, startAngle: -.pi * 0.78, endAngle: -.pi * 0.22, clockwise: false)
        c.strokePath()
    }
    c.setFillColor(color)
    c.fillEllipse(in: CGRect(x: cx - r * 0.11, y: cy - r * 0.11, width: r * 0.22, height: r * 0.22))
}


let white = rgb(255, 255, 255)
let tealTop = rgb(30, 150, 160), tealBot = rgb(12, 80, 100)

for px in [80, 120, 180] {
    // the CarPlay OEM icon: the car with Wi-Fi arcs (wireless CarPlay; a tap gives the screen back to the car)
    let c = makeCtx(px)
    background(c, tealTop, tealBot)
    waves(c, cx: 60, cy: 48, r: 30, color: white)
    carFront(c, cx: 60, y0: 54, w: 66, body: white, cut: tealBot)
    save(c, "oem-icon-\(px).png")
}
print("ok")
