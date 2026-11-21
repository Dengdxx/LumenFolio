package org.lumenfolio.android

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp

@Composable
internal fun FirmwareUpgradeScreen(
    model: FrameUploadViewModel,
    onBluetooth: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val colors = MaterialTheme.colorScheme
    val focus = LocalFocusManager.current
    val choose = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        uri?.let(model::selectFirmware)
    }
    var confirming by rememberSaveable { mutableStateOf(false) }
    val selected = model.firmware
    val feedback = model.firmwareFeedback
    val connected = model.session != null
    val connection = model.bluetooth?.let { "蓝牙 · ${it.name}" } ?: model.address.trim()
    val canUpgrade = selected != null && connected && !model.busy

    Box(
        modifier = modifier.verticalScroll(rememberScrollState()).padding(horizontal = 16.dp, vertical = 20.dp),
        contentAlignment = Alignment.TopCenter,
    ) {
        Box(Modifier.widthIn(max = 560.dp).fillMaxWidth()) {
            Panel {
                Text("固件升级", style = MaterialTheme.typography.titleLarge)
                Text(
                    "唤醒相框并通过局域网或蓝牙连接，然后选择下载好的 LumenFolio 应用固件。",
                    color = colors.onSurfaceVariant,
                    style = MaterialTheme.typography.bodyMedium,
                )
                FrameConnectionField(
                    model.address, model.bluetooth, model.frameIdentity, model::editAddress, onBluetooth,
                    enabled = !model.busy,
                )
                model.identityNotice?.let {
                    Text(it, color = colors.error, style = MaterialTheme.typography.bodySmall)
                }
                LumenToneButton(
                    onClick = {
                        focus.clearFocus()
                        // 文件提供器可能没有为 .bin 声明 MIME，由 Go 检查实际镜像内容。
                        choose.launch(arrayOf("*/*"))
                    },
                    tone = colors.tertiaryContainer,
                    enabled = !model.busy,
                    modifier = Modifier.fillMaxWidth(),
                    icon = R.drawable.ic_folder,
                ) {
                    Text("选择固件 .bin")
                }
                if (selected != null) {
                    Surface(
                        color = colors.secondaryContainer,
                        contentColor = colors.onSurface,
                        shape = CardShape,
                        border = BorderStroke(2.dp, colors.outline),
                    ) {
                        Column(
                            modifier = Modifier.fillMaxWidth().padding(12.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            Text(selected.name, style = MaterialTheme.typography.titleSmall)
                            Text("固件版本 ${selected.version}", style = MaterialTheme.typography.bodyMedium)
                        }
                    }
                }
                LumenButton(
                    onClick = {
                        focus.clearFocus()
                        confirming = true
                    },
                    enabled = canUpgrade,
                    modifier = Modifier.fillMaxWidth(),
                    icon = R.drawable.ic_upload,
                ) {
                    Text("开始升级")
                }
                if (model.busy) {
                    val fraction = feedback?.fraction
                    if (fraction == null) {
                        LinearProgressIndicator(
                            modifier = Modifier.fillMaxWidth(),
                            color = colors.primary,
                            trackColor = colors.surfaceVariant,
                        )
                    } else {
                        LinearProgressIndicator(
                            progress = { fraction },
                            modifier = Modifier.fillMaxWidth(),
                            color = colors.primary,
                            trackColor = colors.surfaceVariant,
                        )
                    }
                }
                if (feedback != null) {
                    Text(
                        feedback.message,
                        modifier = Modifier.semantics { liveRegion = LiveRegionMode.Polite },
                        color = if (feedback.error) colors.error else colors.onSurfaceVariant,
                        style = MaterialTheme.typography.bodyMedium,
                    )
                }
            }
        }
    }

    if (confirming && selected != null && canUpgrade) {
        AlertDialog(
            onDismissRequest = { confirming = false },
            title = { Text("确认固件升级") },
            text = {
                Text("相框 $connection\n固件 ${selected.name}\n版本 ${selected.version}\n\n升级期间请保持相框供电和当前连接，等待 App 确认重启后的固件。")
            },
            confirmButton = {
                TextButton(onClick = {
                    confirming = false
                    model.upgradeFirmware()
                }) { Text("确认升级") }
            },
            dismissButton = { TextButton(onClick = { confirming = false }) { Text("取消") } },
        )
    }
}
