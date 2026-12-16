package com.ervinos.launcher

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.rotate
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import kotlin.math.cos
import kotlin.math.sin

/**
 * Custom Xiaomi HyperOS-inspired orbital gradient ring spinner.
 * Smooth continuous gradient arc + subtle inner luminous pulse (NOT One UI dots).
 */
@Composable
fun HyperOsSpinner(
    modifier: Modifier = Modifier,
    size: Dp = 56.dp,
    strokeWidth: Dp = 4.5.dp,
    primaryColor: Color = Color(0xFF2B6CF6),
    secondaryColor: Color = Color(0xFF60A5FA),
) {
    val transition = rememberInfiniteTransition(label = "hyperos_spinner")
    val angle by transition.animateFloat(
        initialValue = 0f,
        targetValue = 360f,
        animationSpec = infiniteRepeatable(
            animation = tween(durationMillis = 1050, easing = LinearEasing),
            repeatMode = RepeatMode.Restart,
        ),
        label = "angle",
    )
    val pulse by transition.animateFloat(
        initialValue = 0.35f,
        targetValue = 1.0f,
        animationSpec = infiniteRepeatable(
            animation = tween(durationMillis = 900, easing = LinearEasing),
            repeatMode = RepeatMode.Reverse,
        ),
        label = "pulse",
    )

    Canvas(modifier = modifier.size(size)) {
        val sw = strokeWidth.toPx()
        val inset = sw / 2f + 2f
        val arcSize = Size(this.size.width - inset * 2f, this.size.height - inset * 2f)
        val topLeft = Offset(inset, inset)

        // Subtle HyperOS ambient track
        drawArc(
            color = primaryColor.copy(alpha = 0.14f),
            startAngle = 0f,
            sweepAngle = 360f,
            useCenter = false,
            topLeft = topLeft,
            size = arcSize,
            style = Stroke(width = sw, cap = StrokeCap.Round),
        )

        // Primary HyperOS luminous sweep arc
        rotate(degrees = angle) {
            drawArc(
                brush = Brush.sweepGradient(
                    0.00f to Color.Transparent,
                    0.35f to secondaryColor.copy(alpha = 0.45f),
                    0.82f to primaryColor,
                    1.00f to Color(0xFF93C5FD),
                ),
                startAngle = 0f,
                sweepAngle = 290f,
                useCenter = false,
                topLeft = topLeft,
                size = arcSize,
                style = Stroke(width = sw, cap = StrokeCap.Round),
            )
            // Leading HyperOS glow tip dot
            val rad = Math.toRadians(290.0)
            val cx = center.x + (arcSize.width / 2f) * cos(rad).toFloat()
            val cy = center.y + (arcSize.height / 2f) * sin(rad).toFloat()
            drawCircle(
                color = Color.White.copy(alpha = 0.9f),
                radius = sw * 0.42f,
                center = Offset(cx, cy),
            )
        }

        // Subtle HyperOS center breathing core
        drawCircle(
            color = primaryColor.copy(alpha = 0.16f * pulse),
            radius = this.size.minDimension * 0.16f,
            center = center,
        )
        drawCircle(
            color = secondaryColor.copy(alpha = 0.55f * pulse),
            radius = this.size.minDimension * 0.07f,
            center = center,
        )
    }
}
