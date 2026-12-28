package com.agridose.app

import android.app.DatePickerDialog
import android.app.TimePickerDialog
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.google.gson.JsonObject
import java.text.DateFormat
import java.util.Calendar

@Composable
fun ScheduleSettings(vm: AgriViewModel) {
    val context = androidx.compose.ui.platform.LocalContext.current
    val c by vm.config.collectAsState()
    var height by remember { mutableStateOf(value(c, "tank_height_cm", "18")) }
    var radius by remember { mutableStateOf(value(c, "tank_radius_cm", "4")) }
    var bottom by remember { mutableStateOf(value(c, "sensor_bottom_distance_cm", "25.5")) }
    var hours by remember { mutableStateOf(value(c, "refill_hours", "24")) }
    var triggerChoice by remember { mutableStateOf("current") }
    var customEpoch by remember { mutableStateOf<Long?>(null) }
    var showConfirmation by remember { mutableStateOf(false) }
    val calendar = remember { Calendar.getInstance() }

    fun chooseCustomDate() {
        DatePickerDialog(
            context,
            { _, year, month, day ->
                calendar.set(year, month, day)
                TimePickerDialog(
                    context,
                    { _, hour, minute ->
                        calendar.set(Calendar.HOUR_OF_DAY, hour)
                        calendar.set(Calendar.MINUTE, minute)
                        calendar.set(Calendar.SECOND, 0)
                        customEpoch = calendar.timeInMillis / 1000
                        triggerChoice = "custom"
                    },
                    calendar.get(Calendar.HOUR_OF_DAY),
                    calendar.get(Calendar.MINUTE),
                    true
                ).show()
            },
            calendar.get(Calendar.YEAR), calendar.get(Calendar.MONTH), calendar.get(Calendar.DAY_OF_MONTH)
        ).show()
    }

    LazyColumn(Modifier.fillMaxSize().padding(16.dp)) {
        item {
            CardBox("Advanced settings") {
                OutlinedTextField(height, { height = it }, label = { Text("Tank height (cm)") })
                OutlinedTextField(radius, { radius = it }, label = { Text("Tank radius (cm)") })
                OutlinedTextField(bottom, { bottom = it }, label = { Text("Sensor-to-bottom (cm)") })
                OutlinedTextField(hours, { hours = it }, label = { Text("Standard interval (hours)") })
                Button(onClick = {
                    val body = JsonObject().apply {
                        addProperty("tank_shape", "cylindrical")
                        addProperty("tank_height_cm", height.toFloatOrNull() ?: 18f)
                        addProperty("tank_radius_cm", radius.toFloatOrNull() ?: 4f)
                        addProperty("sensor_bottom_distance_cm", bottom.toFloatOrNull() ?: 25.5f)
                        addProperty("refill_hours", hours.toIntOrNull() ?: 24)
                    }
                    vm.action { api, auth -> api.updateConfig(auth, body) }
                }) { Text("Save settings") }
            }
        }
        item {
            CardBox("Schedule settings") {
                Text("Adjust Last Trigger Time", style = MaterialTheme.typography.titleMedium)
                Text("This changes the saved test schedule on the ESP8266. It does not dispense medicine or change stock.", style = MaterialTheme.typography.bodySmall)
                Spacer(Modifier.height(8.dp))
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(triggerChoice == "current", { triggerChoice = "current" }, label = { Text("Current time") })
                    FilterChip(triggerChoice == "30", { triggerChoice = "30" }, label = { Text("30 min ago") })
                }
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(triggerChoice == "60", { triggerChoice = "60" }, label = { Text("1 hour ago") })
                    FilterChip(triggerChoice == "custom", { chooseCustomDate() }, label = { Text("Custom date/time") })
                }
                customEpoch?.let { Text("Selected: ${DateFormat.getDateTimeInstance().format(java.util.Date(it * 1000))}") }
                Button(onClick = { showConfirmation = true }, enabled = triggerChoice != "custom" || customEpoch != null) { Text("Save trigger adjustment") }
            }
        }
        item {
            CardBox("Clock and safety") {
                Button(onClick = { val body = JsonObject().apply { addProperty("epoch", System.currentTimeMillis() / 1000) }; vm.action { api, auth -> api.time(auth, body) } }) { Text("Synchronize device clock") }
                Text("Automation remains controlled by the ESP8266 safety checks.")
            }
        }
    }

    if (showConfirmation) {
        AlertDialog(
            onDismissRequest = { showConfirmation = false },
            title = { Text("Adjust last trigger time?") },
            text = { Text("The ESP8266 schedule will be updated and the new trigger times will be reloaded. No pump will start from this action.") },
            confirmButton = {
                TextButton(onClick = {
                    showConfirmation = false
                    val body = JsonObject().apply {
                        when (triggerChoice) {
                            "current" -> addProperty("offset_minutes", 0)
                            "30" -> addProperty("offset_minutes", 30)
                            "60" -> addProperty("offset_minutes", 60)
                            "custom" -> addProperty("trigger_epoch", customEpoch)
                        }
                        addProperty("confirm_overdue", true)
                    }
                    vm.action { api, auth -> api.adjustTrigger(auth, body) }
                }) { Text("Confirm") }
            },
            dismissButton = { TextButton(onClick = { showConfirmation = false }) { Text("Cancel") } }
        )
    }
}
