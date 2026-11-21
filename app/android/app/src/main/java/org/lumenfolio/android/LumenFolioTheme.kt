package org.lumenfolio.android

import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.Typography
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

// 线稿色块美术的 Android 映射。色值与 app/miniprogram/miniprogram/app.wxss
// 的浅色、深色两套保持一致；改色时三端一起改。
private val InkLight = Color(0xFF161616)
private val PaperLight = Color(0xFFF7F5EE)
private val CardLight = Color(0xFFFFFDF8)
private val MutedLight = Color(0xFF383633)
private val MintLight = Color(0xFFB4E8D2)
private val YellowLight = Color(0xFFFAE69B)
private val BlueLight = Color(0xFFBCE0F7)
private val CoralLight = Color(0xFFF8BDBD)

private val InkDark = Color(0xFFF4EEE2)
private val PaperDark = Color(0xFF0C1117)
private val CardDark = Color(0xFF1B242E)
private val FieldDark = Color(0xFF131921)
private val MutedDark = Color(0xFFC7C0B3)
private val MintDark = Color(0xFF2E6150)
private val YellowDark = Color(0xFF6B5A22)
private val BlueDark = Color(0xFF2A5375)
private val CoralDark = Color(0xFF6E3A3F)

private val DarkColors = darkColorScheme(
    primary = MintLight,
    onPrimary = PaperDark,
    primaryContainer = MintDark,
    onPrimaryContainer = InkDark,
    secondary = YellowLight,
    onSecondary = PaperDark,
    secondaryContainer = YellowDark,
    onSecondaryContainer = InkDark,
    tertiary = BlueLight,
    onTertiary = PaperDark,
    tertiaryContainer = BlueDark,
    onTertiaryContainer = InkDark,
    background = PaperDark,
    onBackground = InkDark,
    surface = CardDark,
    onSurface = InkDark,
    surfaceVariant = FieldDark,
    onSurfaceVariant = MutedDark,
    surfaceContainer = FieldDark,
    surfaceContainerLow = CardDark,
    surfaceContainerLowest = CardDark,
    surfaceContainerHigh = CardDark,
    surfaceContainerHighest = FieldDark,
    outline = InkDark,
    outlineVariant = InkDark.copy(alpha = 0.2f),
    error = CoralLight,
    onError = PaperDark,
    errorContainer = CoralDark,
    onErrorContainer = InkDark,
    inverseSurface = InkDark,
    inverseOnSurface = PaperDark,
    inversePrimary = MintDark,
    surfaceTint = MintDark,
    scrim = Color.Black,
)

private val LightColors = lightColorScheme(
    primary = MintDark,
    onPrimary = PaperLight,
    primaryContainer = MintLight,
    onPrimaryContainer = InkLight,
    secondary = YellowDark,
    onSecondary = PaperLight,
    secondaryContainer = YellowLight,
    onSecondaryContainer = InkLight,
    tertiary = BlueDark,
    onTertiary = PaperLight,
    tertiaryContainer = BlueLight,
    onTertiaryContainer = InkLight,
    background = PaperLight,
    onBackground = InkLight,
    surface = CardLight,
    onSurface = InkLight,
    surfaceVariant = PaperLight,
    onSurfaceVariant = MutedLight,
    surfaceContainer = PaperLight,
    surfaceContainerLow = CardLight,
    surfaceContainerLowest = CardLight,
    surfaceContainerHigh = CardLight,
    surfaceContainerHighest = PaperLight,
    outline = InkLight,
    outlineVariant = InkLight.copy(alpha = 0.2f),
    error = CoralDark,
    onError = PaperLight,
    errorContainer = CoralLight,
    onErrorContainer = InkLight,
    inverseSurface = InkLight,
    inverseOnSurface = PaperLight,
    inversePrimary = MintLight,
    surfaceTint = MintLight,
    scrim = Color.Black,
)

private val LumenShapes = Shapes(
    extraSmall = RoundedCornerShape(8.dp),
    small = RoundedCornerShape(12.dp),
    medium = RoundedCornerShape(16.dp),
    large = RoundedCornerShape(16.dp),
    extraLarge = RoundedCornerShape(24.dp),
)

private val LumenTypography = Typography(
    titleLarge = TextStyle(fontWeight = FontWeight.ExtraBold, fontSize = 22.sp, lineHeight = 28.sp),
    titleMedium = TextStyle(fontWeight = FontWeight.Bold, fontSize = 17.sp, lineHeight = 24.sp),
    titleSmall = TextStyle(fontWeight = FontWeight.Bold, fontSize = 15.sp, lineHeight = 20.sp),
    bodyLarge = TextStyle(fontWeight = FontWeight.Medium, fontSize = 16.sp, lineHeight = 24.sp),
    bodyMedium = TextStyle(fontWeight = FontWeight.Medium, fontSize = 14.sp, lineHeight = 20.sp),
    bodySmall = TextStyle(fontWeight = FontWeight.Medium, fontSize = 12.sp, lineHeight = 18.sp),
    labelLarge = TextStyle(fontWeight = FontWeight.Bold, fontSize = 14.sp, lineHeight = 20.sp),
    labelMedium = TextStyle(fontWeight = FontWeight.Bold, fontSize = 12.sp, lineHeight = 16.sp),
    labelSmall = TextStyle(fontWeight = FontWeight.Bold, fontSize = 11.sp, lineHeight = 16.sp),
)

@Composable
internal fun LumenFolioTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = if (isSystemInDarkTheme()) DarkColors else LightColors,
        shapes = LumenShapes,
        typography = LumenTypography,
        content = content,
    )
}
