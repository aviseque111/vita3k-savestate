package org.vita3k.emulator.overlay

import android.content.Context

val DEFAULT_OVERLAY_MASK: Int =
    InputOverlay.OVERLAY_MASK_BASIC or InputOverlay.OVERLAY_MASK_TOUCH_SCREEN_SWITCH

/** Names of the buttons that can be set to tap-to-hold (same order as InputOverlay.HOLD_TYPES). */
val OVERLAY_HOLD_LABELS: List<String> = listOf(
    "Cross", "Circle", "Square", "Triangle", "L", "R", "L2", "R2", "L3", "R3",
    "Start", "Select", "PS", "Macro 1", "Macro 2", "Macro 3", "Macro 4"
)

/** Names of the buttons a macro can press (same order as InputOverlay.BIND_CONTROLS). */
val OVERLAY_BIND_LABELS: List<String> = listOf(
    "Cross", "Circle", "Square", "Triangle", "L", "R", "L2", "R2", "L3", "R3",
    "Start", "Select", "PS", "D-Up", "D-Down", "D-Left", "D-Right"
)

/** Repeat choices for a macro in milliseconds, 0 = no repeat (held while pressed). */
val OVERLAY_MACRO_INTERVALS_MS: List<Int> = listOf(0, 50, 100, 200, 300, 500)

/**
 * Extra on-screen control options: turn off auto-hide, tap-to-hold buttons and macro buttons.
 * tapToHoldMask: bit n = OVERLAY_HOLD_LABELS[n] is tap-to-hold.
 * macroButtons[i]: bit n = OVERLAY_BIND_LABELS[n] is pressed by macro i (0 = macro not set up).
 */
data class OverlayExtras(
    val autoHideDisabled: Boolean = false,
    val tapToHoldMask: Int = 0,
    val macroButtons: List<Int> = List(InputOverlay.MAX_MACROS) { 0 },
    val macroIntervalMs: List<Int> = List(InputOverlay.MAX_MACROS) { 0 }
) {
    fun withHold(index: Int, enabled: Boolean): OverlayExtras {
        val bit = 1 shl index
        return copy(tapToHoldMask = if (enabled) tapToHoldMask or bit else tapToHoldMask and bit.inv()).normalized()
    }

    fun withMacroButtons(macro: Int, bits: Int): OverlayExtras {
        val updated = macroButtons.toMutableList()
        if (macro in updated.indices) updated[macro] = bits
        return copy(macroButtons = updated).normalized()
    }

    fun withMacroInterval(macro: Int, intervalMs: Int): OverlayExtras {
        val updated = macroIntervalMs.toMutableList()
        if (macro in updated.indices) updated[macro] = intervalMs
        return copy(macroIntervalMs = updated).normalized()
    }

    fun normalized(): OverlayExtras {
        val holdLimit = (1 shl OVERLAY_HOLD_LABELS.size) - 1
        val bindLimit = (1 shl OVERLAY_BIND_LABELS.size) - 1
        val binds = List(InputOverlay.MAX_MACROS) { i -> (macroButtons.getOrElse(i) { 0 }) and bindLimit }
        val intervals = List(InputOverlay.MAX_MACROS) { i -> macroIntervalMs.getOrElse(i) { 0 }.coerceIn(0, 2000) }
        return copy(
            tapToHoldMask = tapToHoldMask and holdLimit,
            macroButtons = binds,
            macroIntervalMs = intervals
        )
    }
}

data class OverlayConfig(
    val overlayMask: Int = DEFAULT_OVERLAY_MASK,
    val overlayScale: Int = 100,
    val overlayOpacity: Int = 100,
    val hideOverlayWhenControllerConnected: Boolean = true,
    val touchSwitchTilt: Boolean = false,
    val extras: OverlayExtras = OverlayExtras()
) {
    val controlsVisible: Boolean
        get() = overlayMask != 0

    val l2r2Visible: Boolean
        get() = overlayMask and InputOverlay.OVERLAY_MASK_L2R2 != 0

    val l3r3Visible: Boolean
        get() = overlayMask and InputOverlay.OVERLAY_MASK_L3R3 != 0

    val touchSwitchVisible: Boolean
        get() = overlayMask and InputOverlay.OVERLAY_MASK_TOUCH_SCREEN_SWITCH != 0

    val hideToggleVisible: Boolean
        get() = overlayMask and InputOverlay.OVERLAY_MASK_HIDE_TOGGLE != 0

    fun activeMask(): Int = if (overlayMask == 0) DEFAULT_OVERLAY_MASK else overlayMask

    fun withControlsVisible(visible: Boolean): OverlayConfig {
        return copy(overlayMask = if (visible) activeMask() else 0).normalized()
    }

    fun withL2R2Visible(visible: Boolean): OverlayConfig {
        val baseMask = activeMask()
        val updatedMask = if (visible) {
            baseMask or InputOverlay.OVERLAY_MASK_L2R2
        } else {
            baseMask and InputOverlay.OVERLAY_MASK_L2R2.inv()
        }
        return copy(overlayMask = updatedMask).normalized()
    }

    fun withL3R3Visible(visible: Boolean): OverlayConfig {
        val baseMask = activeMask()
        val updatedMask = if (visible) {
            baseMask or InputOverlay.OVERLAY_MASK_L3R3
        } else {
            baseMask and InputOverlay.OVERLAY_MASK_L3R3.inv()
        }
        return copy(overlayMask = updatedMask).normalized()
    }

    fun withTouchSwitchVisible(visible: Boolean): OverlayConfig {
        val baseMask = activeMask()
        val updatedMask = if (visible) {
            baseMask or InputOverlay.OVERLAY_MASK_TOUCH_SCREEN_SWITCH
        } else {
            baseMask and InputOverlay.OVERLAY_MASK_TOUCH_SCREEN_SWITCH.inv()
        }
        return copy(overlayMask = updatedMask).normalized()
    }

    fun withHideToggleVisible(visible: Boolean): OverlayConfig {
        val baseMask = activeMask()
        val updatedMask = if (visible) {
            baseMask or InputOverlay.OVERLAY_MASK_HIDE_TOGGLE
        } else {
            baseMask and InputOverlay.OVERLAY_MASK_HIDE_TOGGLE.inv()
        }
        return copy(overlayMask = updatedMask).normalized()
    }

    fun normalized(): OverlayConfig {
        val knownMask = InputOverlay.OVERLAY_MASK_BASIC or
            InputOverlay.OVERLAY_MASK_L2R2 or
            InputOverlay.OVERLAY_MASK_L3R3 or
            InputOverlay.OVERLAY_MASK_TOUCH_SCREEN_SWITCH or
            InputOverlay.OVERLAY_MASK_HIDE_TOGGLE
        return copy(
            overlayMask = overlayMask.coerceAtLeast(0) and knownMask,
            overlayScale = overlayScale.coerceIn(50, 150),
            overlayOpacity = overlayOpacity.coerceIn(20, 100),
            extras = extras.normalized()
        )
    }
}

object OverlayConfigStore {
    fun load(
        context: Context,
        scopeId: String? = null,
        allowGameOverride: Boolean = false
    ): OverlayConfig = OverlayStore.loadConfig(context, scopeId, allowGameOverride)

    fun save(
        context: Context,
        config: OverlayConfig,
        scopeId: String? = null,
        useGameOverride: Boolean = false
    ) {
        OverlayStore.saveConfig(context, config, scopeId, useGameOverride)
    }
}
