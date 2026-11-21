package desktop

import (
	"bytes"
	_ "embed"
	"image"
	"image/color"
	"image/draw"
	"image/png"
	"sync"

	"gioui.org/layout"
	"gioui.org/op/clip"
	"gioui.org/op/paint"
	"gioui.org/unit"
)

//go:embed lumen-folio-icon.png
var brandIconPNG []byte

var brandIcon = sync.OnceValue(func() paint.ImageOp {
	icon, err := png.Decode(bytes.NewReader(brandIconPNG))
	if err != nil {
		panic(err)
	}
	return paint.NewImageOp(icon)
})

//go:embed lumen-folio-wordmark.png
var brandWordmarkPNG []byte

var brandWordmark = sync.OnceValue(func() image.Image {
	wordmark, err := png.Decode(bytes.NewReader(brandWordmarkPNG))
	if err != nil {
		panic(err)
	}
	return wordmark
})

func tintBrandWordmark(foreground color.NRGBA) paint.ImageOp {
	mask := brandWordmark()
	tinted := image.NewRGBA(mask.Bounds())
	draw.DrawMask(tinted, tinted.Bounds(), image.NewUniform(foreground), image.Point{}, mask, mask.Bounds().Min, draw.Src)
	return paint.NewImageOp(tinted)
}

type appColors struct {
	background, surface, field         color.NRGBA
	text, muted, placeholder           color.NRGBA
	primary, onPrimary                 color.NRGBA
	selected, onSelected               color.NRGBA
	outline, divider                   color.NRGBA
	error, onError                     color.NRGBA
	mint, yellow, blue, coral, apricot color.NRGBA
}

// themeColors 返回小程序「线稿色块」美术在桌面端的映射。
// 色值与 app/miniprogram/miniprogram/app.wxss 的浅色、深色两套保持一致；
// 改色时三端一起改，否则同一功能在不同客户端会呈现不同底色。
func themeColors(dark bool) appColors {
	if dark {
		return appColors{
			background: argb(0xFF0C1117), surface: argb(0xFF1B242E), field: argb(0xFF131921),
			text: argb(0xFFF4EEE2), muted: argb(0xFFC7C0B3), placeholder: argb(0xFF8C877D),
			primary: argb(0xFF2E6150), onPrimary: argb(0xFFF4EEE2),
			selected: argb(0xFF2E6150), onSelected: argb(0xFFF4EEE2),
			outline: argb(0xFFF4EEE2), divider: argb(0x33F4EEE2),
			error: argb(0xFF6E3A3F), onError: argb(0xFFF4EEE2),
			mint: argb(0xFF2E6150), yellow: argb(0xFF6B5A22), blue: argb(0xFF2A5375),
			coral: argb(0xFF6E3A3F), apricot: argb(0xFF6F4A32),
		}
	}
	return appColors{
		background: argb(0xFFF7F5EE), surface: argb(0xFFFFFDF8), field: argb(0xFFF7F5EE),
		text: argb(0xFF161616), muted: argb(0xFF383633), placeholder: argb(0xFF6B675E),
		primary: argb(0xFFB4E8D2), onPrimary: argb(0xFF161616),
		selected: argb(0xFFB4E8D2), onSelected: argb(0xFF161616),
		outline: argb(0xFF161616), divider: argb(0x33161616),
		error: argb(0xFFF8BDBD), onError: argb(0xFF161616),
		mint: argb(0xFFB4E8D2), yellow: argb(0xFFFAE69B), blue: argb(0xFFBCE0F7),
		coral: argb(0xFFF8BDBD), apricot: argb(0xFFFBC6A0),
	}
}

func argb(v uint32) color.NRGBA {
	return color.NRGBA{R: uint8(v >> 16), G: uint8(v >> 8), B: uint8(v), A: uint8(v >> 24)}
}

// toneFor 按索引轮换色块，对应小程序列表里 mint、blue、yellow、coral 的循环。
func toneFor(index int, colors appColors) color.NRGBA {
	tones := [...]color.NRGBA{colors.mint, colors.blue, colors.yellow, colors.coral}
	return tones[index%len(tones)]
}

// card 根据内容的实际尺寸绘制表面和描边，内边距由调用方控制。
func (u *ui) card(gtx layout.Context, content layout.Widget) layout.Dimensions {
	return layout.Background{}.Layout(gtx, func(gtx layout.Context) layout.Dimensions {
		size := gtx.Constraints.Min
		borderedSurface(gtx, size, 16, u.colors.surface, u.colors.outline, 2)
		return layout.Dimensions{Size: size}
	}, content)
}

// hardShadow 在表面下缘画一条实心色带，模拟小程序里 4dp 的硬投影；offset 由调用方给出。
// 只画下缘，避免胶囊两侧露出细线；调用方需在布局里留出 offset 的底部空间。
func hardShadow(gtx layout.Context, size image.Point, color color.NRGBA, offset unit.Dp) {
	if color.A == 0 || size.X <= 0 || size.Y <= 0 {
		return
	}
	shift := gtx.Dp(offset)
	band := image.Rect(0, size.Y-shift, size.X, size.Y+shift)
	shape := clip.UniformRRect(band, gtx.Dp(offset))
	paint.FillShape(gtx.Ops, color, shape.Op(gtx.Ops))
}

func roundedSurface(gtx layout.Context, size image.Point, radius unit.Dp, background, border color.NRGBA) {
	borderedSurface(gtx, size, radius, background, border, 1)
}

func borderedSurface(gtx layout.Context, size image.Point, radius unit.Dp, background, border color.NRGBA, width unit.Dp) {
	if size.X <= 0 || size.Y <= 0 {
		return
	}
	shape := clip.UniformRRect(image.Rectangle{Max: size}, gtx.Dp(radius))
	paint.FillShape(gtx.Ops, background, shape.Op(gtx.Ops))
	strokeRoundedWidth(gtx, size, radius, border, width)
}

func strokeRounded(gtx layout.Context, size image.Point, radius unit.Dp, border color.NRGBA) {
	strokeRoundedWidth(gtx, size, radius, border, 1)
}

func strokeRoundedWidth(gtx layout.Context, size image.Point, radius unit.Dp, border color.NRGBA, width unit.Dp) {
	w := gtx.Dp(width)
	if border.A == 0 || w <= 0 {
		return
	}
	bounds := image.Rectangle{Max: size}.Inset(w)
	if bounds.Empty() {
		return
	}
	path := clip.UniformRRect(bounds, max(0, gtx.Dp(radius)-w)).Path(gtx.Ops)
	paint.FillShape(gtx.Ops, border, clip.Stroke{Path: path, Width: float32(w)}.Op())
}
