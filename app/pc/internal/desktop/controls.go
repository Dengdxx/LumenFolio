package desktop

import (
	"image"
	"image/color"

	"gioui.org/font"
	"gioui.org/layout"
	"gioui.org/op"
	"gioui.org/op/clip"
	"gioui.org/op/paint"
	"gioui.org/unit"
	"gioui.org/widget"
	"gioui.org/widget/material"
)

// title 是页面主标题，沿用小程序 800 字重的层级。
func (u *ui) title(text string) layout.Widget {
	return func(gtx layout.Context) layout.Dimensions {
		label := material.Subtitle1(u.theme, text)
		label.Color = u.colors.text
		label.TextSize = unit.Sp(18)
		label.Font.Weight = font.Bold
		label.MaxLines = 1
		return label.Layout(gtx)
	}
}

func (u *ui) section(title string) layout.Widget {
	return u.sectionIcon(title, iconNone)
}

func (u *ui) sectionIcon(title string, icon lineIconKind) layout.Widget {
	return func(gtx layout.Context) layout.Dimensions {
		return layout.Flex{Axis: layout.Horizontal, Alignment: layout.Middle}.Layout(gtx,
			layout.Rigid(func(gtx layout.Context) layout.Dimensions {
				if icon == iconNone {
					return layout.Dimensions{}
				}
				return u.lineIcon(gtx, icon, 14, u.colors.muted)
			}),
			layout.Rigid(func(gtx layout.Context) layout.Dimensions {
				if icon == iconNone {
					return layout.Dimensions{}
				}
				return gap(6)(gtx)
			}),
			layout.Rigid(func(gtx layout.Context) layout.Dimensions {
				label := material.Body2(u.theme, title)
				label.Color = u.colors.muted
				label.TextSize = unit.Sp(13)
				return label.Layout(gtx)
			}),
		)
	}
}

func (u *ui) iconButton(label string, clickable *widget.Clickable, action func(), icon lineIconKind) layout.Widget {
	return u.commandButtonStyle(label, clickable, action, u.colors.surface, u.colors.text, false, icon, false)
}

func (u *ui) iconButtonFull(label string, clickable *widget.Clickable, action func(), icon lineIconKind) layout.Widget {
	return u.commandButtonStyle(label, clickable, action, u.colors.surface, u.colors.text, false, icon, true)
}

func (u *ui) primaryIconButtonFull(label string, clickable *widget.Clickable, action func(), icon lineIconKind) layout.Widget {
	return u.commandButtonStyle(label, clickable, action, u.colors.primary, u.colors.onPrimary, false, icon, true)
}

// toneButton 用色块区分操作类型，对应小程序里的 tone-mint / tone-yellow / tone-blue。
// active 为真时加硬投影，表示当前选中的入口。
func (u *ui) toneButton(label string, clickable *widget.Clickable, action func(), tone color.NRGBA, active bool) layout.Widget {
	return u.toneIconButton(label, clickable, action, tone, active, iconNone)
}

func (u *ui) toneIconButton(label string, clickable *widget.Clickable, action func(), tone color.NRGBA, active bool, icon lineIconKind) layout.Widget {
	return u.commandButtonStyle(label, clickable, action, tone, u.colors.text, active, icon, true)
}

// pillRadius 把胶囊半径限制在高度的一半，避免描边路径的圆弧跑到控件外面。
func pillRadius(gtx layout.Context, size image.Point) unit.Dp {
	scale := gtx.Metric.PxPerDp
	if scale <= 0 {
		scale = 1
	}
	half := unit.Dp(float32(size.Y) / scale / 2)
	if half < 18 {
		return half
	}
	return 18
}

func (u *ui) commandButtonStyle(labelText string, clickable *widget.Clickable, action func(), background, foreground color.NRGBA, active bool, icon lineIconKind, fullWidth bool) layout.Widget {
	return func(gtx layout.Context) layout.Dimensions {
		// 忙碌时仍向 Gio 注册点击过滤器，避免恢复后的第一下鼠标点击丢失。
		if clickable.Clicked(gtx) && !u.fileBusy {
			action()
		}
		if u.fileBusy {
			gtx = gtx.Disabled()
		}
		if fullWidth {
			gtx.Constraints.Min.X = gtx.Constraints.Max.X
		}
		return clickable.Layout(gtx, func(gtx layout.Context) layout.Dimensions {
			bg, fg, border := background, foreground, u.colors.outline
			if !gtx.Enabled() {
				bg, fg, border = u.colors.field, u.colors.muted, u.colors.divider
			} else if gtx.Focused(clickable) {
				border = u.colors.blue
			}

			label := material.Body2(u.theme, labelText)
			label.Color = fg
			label.Font.Weight = font.Bold
			labelGtx := gtx
			labelGtx.Constraints.Min = image.Point{}
			macro := op.Record(gtx.Ops)
			labelDims := label.Layout(labelGtx)
			call := macro.Stop()

			iconSize, iconGap := 0, 0
			if icon != iconNone {
				iconSize, iconGap = gtx.Dp(18), gtx.Dp(8)
			}
			contentWidth := labelDims.Size.X + iconSize + iconGap
			contentHeight := max(labelDims.Size.Y, iconSize)
			insetX, insetY := gtx.Dp(14), gtx.Dp(9)
			width := contentWidth + 2*insetX
			if fullWidth {
				width = gtx.Constraints.Max.X
			}
			height := contentHeight + 2*insetY
			size := image.Pt(width, height)

			if active && gtx.Enabled() {
				// 投影先画，按钮表面随后覆盖上半部分，只露出下缘。
				hardShadow(gtx, size, u.colors.outline, 3)
			}
			borderedSurface(gtx, size, 12, bg, border, 2)

			startX := (width - contentWidth) / 2
			startY := (height - contentHeight) / 2
			if icon != iconNone {
				iconGtx := gtx
				iconGtx.Constraints = layout.Exact(image.Pt(iconSize, iconSize))
				iconOffset := op.Offset(image.Pt(startX, startY+(contentHeight-iconSize)/2)).Push(gtx.Ops)
				u.lineIcon(iconGtx, icon, unit.Dp(18), fg)
				iconOffset.Pop()
				startX += iconSize + iconGap
			}
			labelOffset := op.Offset(image.Pt(startX, startY+(contentHeight-labelDims.Size.Y)/2)).Push(gtx.Ops)
			call.Add(gtx.Ops)
			labelOffset.Pop()
			return layout.Dimensions{Size: size}
		})
	}
}

// choice 在列表内撑满宽度，并沿用手机端选中色。
func (u *ui) choice(gtx layout.Context, clickable *widget.Clickable, label string, selected bool) layout.Dimensions {
	return u.choiceLayout(gtx, clickable, selected, func(gtx layout.Context, foreground color.NRGBA) layout.Dimensions {
		l := material.Body1(u.theme, label)
		l.Color = foreground
		return l.Layout(gtx)
	})
}

func (u *ui) choiceLayout(gtx layout.Context, clickable *widget.Clickable, selected bool, content func(layout.Context, color.NRGBA) layout.Dimensions) layout.Dimensions {
	gtx.Constraints.Min.X = gtx.Constraints.Max.X
	return clickable.Layout(gtx, func(gtx layout.Context) layout.Dimensions {
		bg, fg := u.colors.surface, u.colors.text
		switch {
		case selected:
			bg, fg = u.colors.selected, u.colors.onSelected
		case clickable.Hovered():
			bg = u.colors.field
		}
		macro := op.Record(gtx.Ops)
		dims := layout.Inset{Top: unit.Dp(7), Bottom: unit.Dp(7), Left: unit.Dp(12), Right: unit.Dp(12)}.Layout(gtx,
			func(gtx layout.Context) layout.Dimensions { return content(gtx, fg) })
		call := macro.Stop()

		size := image.Point{X: gtx.Constraints.Max.X, Y: dims.Size.Y}
		border := u.colors.outline
		if gtx.Focused(clickable) {
			border = u.colors.blue
		}
		if selected {
			hardShadow(gtx, size, u.colors.outline, 3)
		}
		borderedSurface(gtx, size, 12, bg, border, 2)
		call.Add(gtx.Ops)
		return layout.Dimensions{Size: size}
	})
}

func (u *ui) tabButton(label string, clickable *widget.Clickable, active bool, action func()) layout.Widget {
	return u.tabButtonIcon(label, clickable, active, action, iconNone)
}

func (u *ui) tabButtonIcon(labelText string, clickable *widget.Clickable, active bool, action func(), icon lineIconKind) layout.Widget {
	return func(gtx layout.Context) layout.Dimensions {
		if clickable.Clicked(gtx) {
			action()
			// active 在本帧布局前计算，额外重绘一帧使高亮与切换后的模式同步。
			gtx.Execute(op.InvalidateCmd{})
		}
		return clickable.Layout(gtx, func(gtx layout.Context) layout.Dimensions {
			bg, fg, border := u.colors.surface, u.colors.muted, u.colors.outline
			if active {
				bg, fg = u.colors.selected, u.colors.onSelected
			} else if !gtx.Enabled() {
				bg, fg, border = u.colors.field, u.colors.muted, u.colors.divider
			} else if clickable.Hovered() {
				bg = u.colors.field
			}
			if gtx.Focused(clickable) {
				border = u.colors.blue
			}

			label := material.Body2(u.theme, labelText)
			label.Color = fg
			label.Font.Weight = font.Bold
			labelGtx := gtx
			labelGtx.Constraints.Min = image.Point{}
			macro := op.Record(gtx.Ops)
			labelDims := label.Layout(labelGtx)
			call := macro.Stop()

			iconSize, iconGap := 0, 0
			if icon != iconNone {
				iconSize, iconGap = gtx.Dp(14), gtx.Dp(6)
			}
			contentHeight := max(labelDims.Size.Y, iconSize)
			insetX, insetY := gtx.Dp(12), gtx.Dp(6)
			width := labelDims.Size.X + iconSize + iconGap + 2*insetX
			height := contentHeight + 2*insetY
			size := image.Pt(width, height)

			if active {
				hardShadow(gtx, size, u.colors.outline, 3)
			}
			borderedSurface(gtx, size, pillRadius(gtx, size), bg, border, 2)

			startX := insetX
			startY := (height - contentHeight) / 2
			if icon != iconNone {
				iconGtx := gtx
				iconGtx.Constraints = layout.Exact(image.Pt(iconSize, iconSize))
				iconOffset := op.Offset(image.Pt(startX, startY+(contentHeight-iconSize)/2)).Push(gtx.Ops)
				u.lineIcon(iconGtx, icon, unit.Dp(14), fg)
				iconOffset.Pop()
				startX += iconSize + iconGap
			}
			labelOffset := op.Offset(image.Pt(startX, startY+(contentHeight-labelDims.Size.Y)/2)).Push(gtx.Ops)
			call.Add(gtx.Ops)
			labelOffset.Pop()
			return layout.Dimensions{Size: size}
		})
	}
}

func (u *ui) hostField(gtx layout.Context) layout.Dimensions {
	if u.bluetoothConnected() {
		return layout.Inset{Top: 6, Bottom: 6, Left: 8, Right: 8}.Layout(gtx, u.section(u.deviceLabel()))
	}
	if u.upload.cancelSend != nil {
		gtx = gtx.Disabled()
	}
	gtx.Constraints.Min.X = gtx.Constraints.Max.X
	editor := material.Editor(u.theme, &u.hostEditor, "192.168.137.42")
	editor.Color = u.colors.text
	editor.HintColor = u.colors.placeholder
	editor.TextSize = unit.Sp(14)
	return layout.Background{}.Layout(gtx, func(gtx layout.Context) layout.Dimensions {
		size := gtx.Constraints.Min
		border := u.colors.outline
		if !gtx.Enabled() {
			border = u.colors.divider
		} else if gtx.Focused(&u.hostEditor) {
			border = u.colors.blue
		}
		borderedSurface(gtx, size, 12, u.colors.field, border, 2)
		return layout.Dimensions{Size: size}
	}, func(gtx layout.Context) layout.Dimensions {
		return layout.Inset{Top: 6, Bottom: 6, Left: 10, Right: 10}.Layout(gtx, editor.Layout)
	})
}

func gap(dp unit.Dp) layout.Widget {
	return func(gtx layout.Context) layout.Dimensions {
		return layout.Spacer{Height: dp, Width: dp}.Layout(gtx)
	}
}

func fill(gtx layout.Context, c color.NRGBA) {
	rect := clip.Rect{Max: gtx.Constraints.Max}.Push(gtx.Ops)
	paint.ColorOp{Color: c}.Add(gtx.Ops)
	paint.PaintOp{}.Add(gtx.Ops)
	rect.Pop()
}
