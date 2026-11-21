package desktop

import (
	"image"
	"image/color"

	"gioui.org/f32"
	"gioui.org/layout"
	"gioui.org/op/clip"
	"gioui.org/op/paint"
	"gioui.org/unit"
)

type lineIconKind uint8

const (
	iconNone lineIconKind = iota
	iconCheck
	iconWiFi
	iconBluetooth
	iconCrop
	iconSparkles
	iconPalette
	iconFlash
	iconSD
	iconUpload
	iconDownload
	iconFolder
	iconRefresh
	iconClose
	iconBack
)

// lineIcon 按 24×24 视图框绘制 2dp 墨线图标，颜色由调用方给出。
// 图标只用于按钮和标题的视觉提示，不注册点击区域。
func (u *ui) lineIcon(gtx layout.Context, kind lineIconKind, size unit.Dp, ink color.NRGBA) layout.Dimensions {
	px := gtx.Dp(size)
	if px <= 0 || kind == iconNone {
		return layout.Dimensions{}
	}
	gtx.Constraints = layout.Exact(image.Pt(px, px))
	scale := float32(px) / 24
	stroke := float32(gtx.Dp(unit.Dp(2)))
	if stroke < 1 {
		stroke = 1
	}
	pt := func(x, y float32) f32.Point { return f32.Pt(x*scale, y*scale) }

	var path clip.Path
	hasPath := false
	beginPath := func() {
		path.Begin(gtx.Ops)
		hasPath = true
	}
	move := func(x, y float32) { path.MoveTo(pt(x, y)) }
	line := func(x, y float32) { path.LineTo(pt(x, y)) }
	quad := func(cx, cy, x, y float32) { path.QuadTo(pt(cx, cy), pt(x, y)) }
	closePath := func() { path.Close() }
	ellipse := func(cx, cy, r float32, fill bool) {
		rect := image.Rect(int((cx-r)*scale), int((cy-r)*scale), int((cx+r)*scale), int((cy+r)*scale))
		e := clip.Ellipse(rect)
		if fill {
			paint.FillShape(gtx.Ops, ink, e.Op(gtx.Ops))
			return
		}
		paint.FillShape(gtx.Ops, ink, clip.Stroke{Path: e.Path(gtx.Ops), Width: stroke}.Op())
	}
	roundRect := func(x1, y1, x2, y2, r float32) {
		rect := image.Rect(int(x1*scale), int(y1*scale), int(x2*scale), int(y2*scale))
		rr := clip.UniformRRect(rect, int(r*scale))
		paint.FillShape(gtx.Ops, ink, clip.Stroke{Path: rr.Path(gtx.Ops), Width: stroke}.Op())
	}

	switch kind {
	case iconCheck:
		beginPath()
		move(20, 6)
		line(9, 17)
		line(4, 12)
	case iconWiFi:
		ellipse(12, 20, 1.2, true)
		beginPath()
		move(5, 12.55)
		quad(12, 7, 19.08, 12.55)
		move(1.42, 9)
		quad(12, 1, 22.58, 9)
		move(8.53, 16.11)
		quad(12, 13, 15.48, 16.11)
	case iconBluetooth:
		beginPath()
		move(6.5, 6.5)
		line(17.5, 17.5)
		line(12, 23)
		line(12, 1)
		line(17.5, 6.5)
		line(6.5, 17.5)
	case iconCrop:
		roundRect(4, 3, 20, 21, 3)
		ellipse(9.5, 8.5, 1.8, false)
		beginPath()
		move(4, 16)
		line(8.5, 11.5)
		quad(10.1, 10, 11.3, 11.5)
		line(16, 16)
		move(14, 14)
		line(16, 12)
		quad(17.4, 10.5, 18.8, 12)
		line(20, 13.2)
	case iconSparkles:
		beginPath()
		move(12, 3)
		line(13.9, 8.1)
		line(19, 10)
		line(13.9, 11.9)
		line(12, 17)
		line(10.1, 11.9)
		line(5, 10)
		line(10.1, 8.1)
		closePath()
		move(19, 16)
		line(19.9, 18.1)
		line(22, 19)
		line(19.9, 19.9)
		line(19, 22)
		line(18.1, 19.9)
		line(16, 19)
		line(18.1, 18.1)
		closePath()
	case iconPalette:
		ellipse(12, 12, 10, false)
		ellipse(13.5, 6.5, 0.8, true)
		ellipse(17.5, 10.5, 0.8, true)
		ellipse(8.5, 7.5, 0.8, true)
		ellipse(6.5, 12.5, 0.8, true)
		beginPath()
		move(12, 22)
		line(12, 19)
	case iconFlash:
		beginPath()
		move(13, 2)
		line(4, 14)
		line(11, 14)
		line(10, 22)
		line(20, 9)
		line(13, 9)
		closePath()
	case iconSD:
		roundRect(4, 2, 20, 22, 2)
		beginPath()
		move(6, 2)
		line(15, 2)
		line(20, 7)
		move(8, 6)
		line(8, 10)
		move(11, 6)
		line(11, 10)
		move(14, 6)
		line(14, 10)
	case iconUpload:
		beginPath()
		move(21, 15)
		line(21, 19)
		quad(21, 21, 19, 21)
		line(5, 21)
		quad(3, 21, 3, 19)
		line(3, 15)
		move(17, 8)
		line(12, 3)
		line(7, 8)
		move(12, 3)
		line(12, 15)
	case iconDownload:
		beginPath()
		move(21, 15)
		line(21, 19)
		quad(21, 21, 19, 21)
		line(5, 21)
		quad(3, 21, 3, 19)
		line(3, 15)
		move(7, 10)
		line(12, 15)
		line(17, 10)
		move(12, 3)
		line(12, 15)
	case iconFolder:
		beginPath()
		move(22, 19)
		quad(22, 21, 20, 21)
		line(4, 21)
		quad(2, 21, 2, 19)
		line(2, 5)
		quad(2, 3, 4, 3)
		line(9, 3)
		line(11, 6)
		line(20, 6)
		quad(22, 6, 22, 8)
		closePath()
	case iconRefresh:
		beginPath()
		move(23, 4)
		line(23, 10)
		line(17, 10)
		move(20.49, 15)
		quad(20, 20, 12, 20)
		quad(4, 20, 4, 12)
		quad(4, 4, 12, 4)
		quad(18, 4, 20.49, 8)
	case iconClose:
		beginPath()
		move(18, 6)
		line(6, 18)
		move(6, 6)
		line(18, 18)
	case iconBack:
		beginPath()
		move(20, 12)
		line(4, 12)
		move(10, 6)
		line(4, 12)
		line(10, 18)
	}

	if hasPath {
		paint.FillShape(gtx.Ops, ink, clip.Stroke{Path: path.End(), Width: stroke}.Op())
	}
	return layout.Dimensions{Size: image.Pt(px, px)}
}
