package com.nuvio.app.features.player

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Slider
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import nuvio.composeapp.generated.resources.Res
import nuvio.composeapp.generated.resources.vr_cinema_distance
import nuvio.composeapp.generated.resources.vr_cinema_done
import nuvio.composeapp.generated.resources.vr_cinema_height
import nuvio.composeapp.generated.resources.vr_cinema_position_title
import nuvio.composeapp.generated.resources.vr_cinema_reset
import nuvio.composeapp.generated.resources.vr_cinema_rotation
import nuvio.composeapp.generated.resources.vr_cinema_screen_width
import org.jetbrains.compose.resources.stringResource
import kotlin.math.roundToInt

@Composable
internal fun VrCinemaControlsDialog(
    placement: VrCinemaPlacement,
    onPlacementChange: (VrCinemaPlacement) -> Unit,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(Res.string.vr_cinema_position_title)) },
        text = {
            Column {
                CinemaPositionSlider(stringResource(Res.string.vr_cinema_distance), placement.distanceMeters, 0.5f..12f, "m") {
                    onPlacementChange(placement.copy(distanceMeters = it))
                }
                CinemaPositionSlider(stringResource(Res.string.vr_cinema_screen_width), placement.widthMeters, 0.5f..8f, "m") {
                    onPlacementChange(placement.copy(widthMeters = it))
                }
                CinemaPositionSlider(stringResource(Res.string.vr_cinema_height), placement.verticalOffsetMeters, -2f..2f, "m") {
                    onPlacementChange(placement.copy(verticalOffsetMeters = it))
                }
                CinemaPositionSlider(stringResource(Res.string.vr_cinema_rotation), placement.yawRadians * 180f / kotlin.math.PI.toFloat(), -180f..180f, "°") {
                    onPlacementChange(placement.copy(yawRadians = it * kotlin.math.PI.toFloat() / 180f))
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) { Text(stringResource(Res.string.vr_cinema_done)) }
        },
        dismissButton = {
            TextButton(onClick = { onPlacementChange(VrCinemaPlacement()) }) { Text(stringResource(Res.string.vr_cinema_reset)) }
        },
    )
}

@Composable
private fun CinemaPositionSlider(
    label: String,
    value: Float,
    range: ClosedFloatingPointRange<Float>,
    unit: String,
    onValueChange: (Float) -> Unit,
) {
    Column(Modifier.fillMaxWidth().padding(vertical = 4.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(label)
            Spacer(Modifier.width(8.dp))
            Text("${(value * 10f).roundToInt() / 10f}$unit")
        }
        Slider(value = value, onValueChange = onValueChange, valueRange = range)
    }
}
