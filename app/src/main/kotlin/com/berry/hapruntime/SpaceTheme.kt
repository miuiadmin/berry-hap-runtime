package com.berry.hapruntime

import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color

private val BerryLightColors = lightColorScheme(
    primary = Color(0xFF6D28D9),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFFEDE9FE),
    onPrimaryContainer = Color(0xFF3B0764),
    secondary = Color(0xFF4C1D95),
    surface = Color(0xFFFAF9FC),
    surfaceVariant = Color(0xFFF1EDF7),
    onSurface = Color(0xFF18151F),
    onSurfaceVariant = Color(0xFF5A5366),
    background = Color(0xFFFAF9FC),
    onBackground = Color(0xFF18151F),
)

private val BerryDarkColors = darkColorScheme(
    primary = Color(0xFFC4B5FD),
    onPrimary = Color(0xFF2E1065),
    primaryContainer = Color(0xFF4C1D95),
    onPrimaryContainer = Color(0xFFEDE9FE),
    secondary = Color(0xFFA78BFA),
    surface = Color(0xFF121017),
    surfaceVariant = Color(0xFF1F1B28),
    onSurface = Color(0xFFF3EFFA),
    onSurfaceVariant = Color(0xFFB7AEC7),
    background = Color(0xFF121017),
    onBackground = Color(0xFFF3EFFA),
)

@Composable
fun BerrySpaceTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = if (isSystemInDarkTheme()) BerryDarkColors else BerryLightColors,
        content = content,
    )
}
