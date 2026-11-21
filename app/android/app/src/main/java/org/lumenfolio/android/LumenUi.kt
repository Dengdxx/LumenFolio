package org.lumenfolio.android

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilterChip
import androidx.compose.material3.FilterChipDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp

internal val CardShape = RoundedCornerShape(16.dp)
internal val ControlShape = RoundedCornerShape(12.dp)
internal val PillShape = RoundedCornerShape(50)

/** 在表面下缘画一条实心色带，对应小程序的硬投影。只画下缘，避免胶囊两侧露线。 */
internal fun Modifier.hardShadow(color: Color, offset: Dp = 3.dp): Modifier = drawBehind {
    val shift = offset.toPx()
    drawRoundRect(
        color = color,
        topLeft = Offset(0f, size.height - shift),
        size = Size(size.width, shift * 2),
        cornerRadius = CornerRadius(shift),
    )
}

/** 主操作：薄荷色块、2dp 墨线、12dp 圆角。 */
@Composable
internal fun LumenButton(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    icon: Int? = null,
    content: @Composable RowScope.() -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    Button(
        onClick = onClick,
        enabled = enabled,
        modifier = modifier.heightIn(min = 48.dp),
        shape = ControlShape,
        elevation = null,
        border = BorderStroke(2.dp, colors.outline),
        colors = ButtonDefaults.buttonColors(
            containerColor = colors.primaryContainer,
            contentColor = colors.onPrimaryContainer,
            disabledContainerColor = colors.surfaceVariant,
            disabledContentColor = colors.onSurfaceVariant,
        ),
        content = {
            if (icon != null) {
                Icon(painterResource(icon), contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
            }
            content()
        },
    )
}

/** 次要操作：纸面色块、2dp 墨线。 */
@Composable
internal fun LumenOutlinedButton(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    icon: Int? = null,
    content: @Composable RowScope.() -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    OutlinedButton(
        onClick = onClick,
        enabled = enabled,
        modifier = modifier.heightIn(min = 48.dp),
        shape = ControlShape,
        elevation = null,
        border = BorderStroke(2.dp, colors.outline),
        colors = ButtonDefaults.outlinedButtonColors(
            containerColor = colors.surface,
            contentColor = colors.onSurface,
            disabledContainerColor = colors.surface,
            disabledContentColor = colors.onSurfaceVariant,
        ),
        content = {
            if (icon != null) {
                Icon(painterResource(icon), contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
            }
            content()
        },
    )
}

/** 色块操作：用 tone 区分入口，选中时加硬投影。 */
@Composable
internal fun LumenToneButton(
    onClick: () -> Unit,
    tone: Color,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    selected: Boolean = false,
    icon: Int? = null,
    content: @Composable RowScope.() -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    Button(
        onClick = onClick,
        enabled = enabled,
        modifier = modifier
            .fillMaxWidth()
            .then(if (selected) Modifier.hardShadow(colors.outline) else Modifier)
            .heightIn(min = 52.dp),
        shape = ControlShape,
        elevation = null,
        border = BorderStroke(2.dp, colors.outline),
        colors = ButtonDefaults.buttonColors(
            containerColor = tone,
            contentColor = colors.onSurface,
            disabledContainerColor = colors.surfaceVariant,
            disabledContentColor = colors.onSurfaceVariant,
        ),
        content = {
            if (icon != null) {
                Icon(painterResource(icon), contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
            }
            content()
        },
    )
}

/** 双行色块卡片，对应小程序的 bento-tile / task-bar。 */
@Composable
internal fun LumenToneTile(
    title: String,
    subtitle: String,
    tone: Color,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    selected: Boolean = false,
    enabled: Boolean = true,
    icon: Int? = null,
) {
    val colors = MaterialTheme.colorScheme
    Column(
        modifier = modifier
            .fillMaxWidth()
            .then(if (selected) Modifier.hardShadow(colors.outline) else Modifier)
            .clip(CardShape)
            .background(if (enabled) tone else colors.surfaceVariant)
            .border(2.dp, colors.outline, CardShape)
            .clickable(enabled = enabled, onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            if (icon != null) {
                Icon(painterResource(icon), contentDescription = null, modifier = Modifier.size(20.dp))
            }
            Text(title, style = MaterialTheme.typography.titleMedium, color = colors.onSurface)
        }
        Text(
            subtitle,
            style = MaterialTheme.typography.bodySmall,
            color = colors.onSurface.copy(alpha = 0.75f),
        )
    }
}

/** 胶囊筛选块，选中用薄荷色。 */
@Composable
internal fun LumenFilterChip(
    selected: Boolean,
    onClick: () -> Unit,
    label: String,
    enabled: Boolean = true,
    icon: Int? = null,
    selectedTone: Color? = null,
) {
    val colors = MaterialTheme.colorScheme
    val leadingIconContent: (@Composable () -> Unit)? = if (icon != null) {
        { Icon(painterResource(icon), contentDescription = null, modifier = Modifier.size(16.dp)) }
    } else {
        null
    }
    FilterChip(
        selected = selected,
        onClick = onClick,
        enabled = enabled,
        label = { Text(label) },
        leadingIcon = leadingIconContent,
        modifier = if (selected) Modifier.hardShadow(colors.outline) else Modifier,
        shape = PillShape,
        elevation = null,
        border = BorderStroke(2.dp, colors.outline),
        colors = FilterChipDefaults.filterChipColors(
            containerColor = colors.surface,
            labelColor = colors.onSurface,
            selectedContainerColor = selectedTone ?: colors.primaryContainer,
            selectedLabelColor = colors.onPrimaryContainer,
        ),
    )
}

/** 杏色块在深浅主题下取不同明度，供 Flash 等第三类入口使用。 */
@Composable
internal fun apricotTone(): Color = if (isSystemInDarkTheme()) Color(0xFF6F4A32) else Color(0xFFFBC6A0)

/** 线稿容器卡片：纸面、2dp 墨线、16dp 圆角。 */
@Composable
internal fun Panel(content: @Composable ColumnScope.() -> Unit) {
    val colors = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = CardShape,
        color = colors.surface,
        border = BorderStroke(2.dp, colors.outline),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
            content = content,
        )
    }
}
