package org.vita3k.emulator.ui.screens.settings

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import org.vita3k.emulator.overlay.InputOverlay
import org.vita3k.emulator.overlay.OVERLAY_BIND_LABELS
import org.vita3k.emulator.overlay.OVERLAY_HOLD_LABELS
import org.vita3k.emulator.overlay.OVERLAY_MACRO_INTERVALS_MS
import org.vita3k.emulator.overlay.OverlayConfig
import org.vita3k.emulator.overlay.OverlayExtras

/**
 * Extra on-screen control options shown at the end of the Controls section:
 * turn off auto-hide, tap-to-hold buttons and macro buttons.
 */
@Composable
internal fun OverlayExtrasRows(
    overlayConfig: OverlayConfig,
    onOverlayConfigChange: (OverlayConfig) -> Unit,
    onShowHelp: (SettingsHelpEntry) -> Unit
) {
    val extras = overlayConfig.extras
    var editingMacro by remember { mutableStateOf(-1) }

    Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
        SettingsToggleRow(
            title = "Turn off auto-hide",
            checked = extras.autoHideDisabled,
            onCheckedChange = {
                onOverlayConfigChange(overlayConfig.copy(extras = extras.copy(autoHideDisabled = it)))
            },
            enabled = overlayConfig.controlsVisible,
            help = SettingsHelpEntry(
                title = "Turn off auto-hide",
                body = "When this is on, the on-screen buttons never fade out by themselves. " +
                    "When it is off they hide after a few seconds without touching them.",
                scope = SettingsScope.Global
            ),
            onShowHelp = onShowHelp
        )

        Text("Tap to hold", style = MaterialTheme.typography.titleSmall)
        Text(
            "Selected buttons stay pressed after one tap and are released by the next tap. " +
                "Opening the pause menu releases them.",
            style = MaterialTheme.typography.bodySmall
        )
        OverlayToggleGrid(
            labels = OVERLAY_HOLD_LABELS,
            mask = extras.tapToHoldMask,
            enabled = overlayConfig.controlsVisible,
            onToggle = { index, selected ->
                onOverlayConfigChange(overlayConfig.copy(extras = extras.withHold(index, selected)))
            }
        )

        Text("Macro buttons", style = MaterialTheme.typography.titleSmall)
        Text(
            "A macro is an extra on-screen button that presses several buttons at once. " +
                "It appears on screen once it has at least one button. Move it with Edit layout.",
            style = MaterialTheme.typography.bodySmall
        )
        for (macro in 0 until InputOverlay.MAX_MACROS) {
            OutlinedButton(
                onClick = { editingMacro = macro },
                enabled = overlayConfig.controlsVisible,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(macroSummary(extras, macro), maxLines = 1)
            }
        }
    }

    if (editingMacro in 0 until InputOverlay.MAX_MACROS) {
        val macro = editingMacro
        AlertDialog(
            onDismissRequest = { editingMacro = -1 },
            title = { Text("Macro ${macro + 1}") },
            text = {
                Column(
                    modifier = Modifier.verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Text(
                        "Buttons pressed together when you press this macro:",
                        style = MaterialTheme.typography.bodySmall
                    )
                    OverlayToggleGrid(
                        labels = OVERLAY_BIND_LABELS,
                        mask = extras.macroButtons.getOrElse(macro) { 0 },
                        enabled = true,
                        onToggle = { index, selected ->
                            val bits = extras.macroButtons.getOrElse(macro) { 0 }
                            val updatedBits = if (selected) bits or (1 shl index) else bits and (1 shl index).inv()
                            onOverlayConfigChange(
                                overlayConfig.copy(extras = extras.withMacroButtons(macro, updatedBits))
                            )
                        }
                    )
                    Text(
                        "Repeat: Off keeps the buttons pressed while you hold the macro. " +
                            "A time makes them press and release again and again.",
                        style = MaterialTheme.typography.bodySmall
                    )
                    val currentInterval = extras.macroIntervalMs.getOrElse(macro) { 0 }
                    OVERLAY_MACRO_INTERVALS_MS.chunked(3).forEach { rowValues ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(6.dp)
                        ) {
                            rowValues.forEach { intervalMs ->
                                val label = if (intervalMs == 0) "Off" else "$intervalMs ms"
                                if (intervalMs == currentInterval) {
                                    FilledTonalButton(
                                        onClick = {},
                                        modifier = Modifier.weight(1f),
                                        contentPadding = PaddingValues(horizontal = 2.dp)
                                    ) {
                                        Text(label, maxLines = 1, style = MaterialTheme.typography.labelMedium)
                                    }
                                } else {
                                    OutlinedButton(
                                        onClick = {
                                            onOverlayConfigChange(
                                                overlayConfig.copy(extras = extras.withMacroInterval(macro, intervalMs))
                                            )
                                        },
                                        modifier = Modifier.weight(1f),
                                        contentPadding = PaddingValues(horizontal = 2.dp)
                                    ) {
                                        Text(label, maxLines = 1, style = MaterialTheme.typography.labelMedium)
                                    }
                                }
                            }
                            repeat(3 - rowValues.size) { Spacer(modifier = Modifier.weight(1f)) }
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = { editingMacro = -1 }) { Text("Done") }
            },
            dismissButton = {
                TextButton(
                    onClick = {
                        onOverlayConfigChange(
                            overlayConfig.copy(
                                extras = extras.withMacroButtons(macro, 0).withMacroInterval(macro, 0)
                            )
                        )
                    }
                ) { Text("Clear") }
            }
        )
    }
}

@Composable
private fun OverlayToggleGrid(
    labels: List<String>,
    mask: Int,
    enabled: Boolean,
    onToggle: (Int, Boolean) -> Unit
) {
    val columns = 4
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        labels.indices.chunked(columns).forEach { rowIndices ->
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                rowIndices.forEach { index ->
                    val selected = (mask shr index) and 1 != 0
                    if (selected) {
                        FilledTonalButton(
                            onClick = { onToggle(index, false) },
                            enabled = enabled,
                            modifier = Modifier.weight(1f),
                            contentPadding = PaddingValues(horizontal = 2.dp)
                        ) {
                            Text(labels[index], maxLines = 1, style = MaterialTheme.typography.labelMedium)
                        }
                    } else {
                        OutlinedButton(
                            onClick = { onToggle(index, true) },
                            enabled = enabled,
                            modifier = Modifier.weight(1f),
                            contentPadding = PaddingValues(horizontal = 2.dp)
                        ) {
                            Text(labels[index], maxLines = 1, style = MaterialTheme.typography.labelMedium)
                        }
                    }
                }
                repeat(columns - rowIndices.size) { Spacer(modifier = Modifier.weight(1f)) }
            }
        }
    }
}

private fun macroSummary(extras: OverlayExtras, macro: Int): String {
    val title = "Macro ${macro + 1}"
    val bits = extras.macroButtons.getOrElse(macro) { 0 }
    val names = OVERLAY_BIND_LABELS.filterIndexed { index, _ -> (bits shr index) and 1 != 0 }
    if (names.isEmpty()) {
        return "$title: not set"
    }
    val interval = extras.macroIntervalMs.getOrElse(macro) { 0 }
    val suffix = if (interval > 0) " (repeat $interval ms)" else ""
    return title + ": " + names.joinToString(" + ") + suffix
}
