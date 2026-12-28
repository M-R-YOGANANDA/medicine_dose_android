package com.agridose.app

import android.os.Bundle
import android.util.Base64
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.compose.viewModel
import com.agridose.app.data.*
import com.google.gson.JsonObject
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import okhttp3.OkHttpClient
import retrofit2.Retrofit
import retrofit2.converter.gson.GsonConverterFactory

class MainActivity : ComponentActivity() {
    override fun onCreate(state: Bundle?) { super.onCreate(state); setContent { AgriDoseApp() } }
}

class AgriViewModel(private val context: android.content.Context) : ViewModel() {
    private val prefs = SecurePreferences(context)
    private val _status = MutableStateFlow<JsonObject?>(null); val status = _status.asStateFlow()
    private val _config = MutableStateFlow<JsonObject?>(null); val config = _config.asStateFlow()
    private val _error = MutableStateFlow<String?>(null); val error = _error.asStateFlow()
    private val _loggedIn = MutableStateFlow(false); val loggedIn = _loggedIn.asStateFlow()
    private var api: EspApi? = null; private var auth: String? = null
    init { viewModelScope.launch { val savedAuth = prefs.auth(); if (savedAuth != null) { auth = savedAuth; api = service(prefs.endpoint()); _loggedIn.value = true; refresh() } } }
    private fun service(url: String): EspApi = Retrofit.Builder().baseUrl(if (url.endsWith('/')) url else "$url/").client(OkHttpClient.Builder().build()).addConverterFactory(GsonConverterFactory.create()).build().create(EspApi::class.java)
    fun login(address: String, user: String, password: String) = viewModelScope.launch {
        try {
            val url = if (address.startsWith("http")) address else "http://$address"
            val token = "Basic " + Base64.encodeToString("$user:$password".toByteArray(), Base64.NO_WRAP)
            val candidate = service(url); val response = candidate.login(token)
            if (response["success"]?.asBoolean == true) { api = candidate; auth = token; prefs.save(url, token); _loggedIn.value = true; refresh() }
            else _error.value = response["message"]?.asString ?: "Authentication failed"
        } catch (e: Exception) { _error.value = "Connection failed: ${e.message ?: "device unavailable"}" }
    }
    fun refresh() = viewModelScope.launch { try { val a = api ?: return@launch; val h = auth ?: return@launch; _status.value = a.status(h); _config.value = a.config(h); _error.value = null } catch (e: Exception) { _error.value = "Device unavailable; last data is cached" } }
    fun poll() = viewModelScope.launch { while (_loggedIn.value) { refresh(); delay(5000) } }
    fun action(block: suspend (EspApi, String) -> JsonObject) = viewModelScope.launch { try { val result = block(api!!, auth!!); if (result["success"]?.asBoolean == true) refresh() else _error.value = result["message"]?.asString ?: "Device rejected the request" } catch (e: Exception) { _error.value = "Request could not be confirmed" } }
    fun logout() { _loggedIn.value = false; api = null; auth = null }
}

@Composable fun AgriDoseApp() {
    val context = androidx.compose.ui.platform.LocalContext.current
    val vm: AgriViewModel = viewModel(factory = object : androidx.lifecycle.ViewModelProvider.Factory { @Suppress("UNCHECKED_CAST") override fun <T : ViewModel> create(type: Class<T>) = AgriViewModel(context) as T })
    val loggedIn by vm.loggedIn.collectAsState()
    MaterialTheme(colorScheme = lightColorScheme(primary = Color(0xFF16836B), secondary = Color(0xFFE48B32))) { if (loggedIn) { LaunchedEffect(Unit) { vm.poll() }; MainScreen(vm) } else LoginScreen(vm) }
}

@Composable private fun LoginScreen(vm: AgriViewModel) {
    var address by remember { mutableStateOf("http://192.168.4.1") }; var user by remember { mutableStateOf("admin") }; var password by remember { mutableStateOf("AgriDose@123") }; val error by vm.error.collectAsState()
    Column(Modifier.fillMaxSize().padding(24.dp), horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.Center) {
        Text("💧", style = MaterialTheme.typography.displayLarge); Text("AgriDose", style = MaterialTheme.typography.headlineLarge); Text("Smart Medicine Dosing System", color = Color.Gray); Spacer(Modifier.height(24.dp))
        OutlinedTextField(address, { address = it }, label = { Text("Device address") }, singleLine = true); OutlinedTextField(user, { user = it }, label = { Text("Administrator") }, singleLine = true); OutlinedTextField(password, { password = it }, label = { Text("Password") }, visualTransformation = PasswordVisualTransformation(), singleLine = true)
        Spacer(Modifier.height(12.dp)); Button(onClick = { vm.login(address, user, password) }, modifier = Modifier.fillMaxWidth()) { Text("Connect") }; error?.let { Text(it, color = MaterialTheme.colorScheme.error, modifier = Modifier.padding(12.dp)) }
    }
}

@Composable private fun MainScreen(vm: AgriViewModel) {
    var tab by remember { mutableIntStateOf(0) }; val labels = listOf("Dashboard", "VAZZ", "ACIDAC", "Settings", "Logs")
    Scaffold(bottomBar = { NavigationBar { labels.forEachIndexed { i, label -> NavigationBarItem(selected = tab == i, onClick = { tab = i }, icon = { Text(listOf("⌂", "V", "A", "⚙", "≡")[i]) }, label = { Text(label) }) } } }) { padding -> Box(Modifier.padding(padding)) { when (tab) { 0 -> Dashboard(vm); 1 -> Medicine(vm, "vazz"); 2 -> Medicine(vm, "acidac"); 3 -> ScheduleSettings(vm); else -> Logs(vm) } } }
}

fun value(o: JsonObject?, key: String, fallback: String = "—") = o?.get(key)?.takeUnless { it.isJsonNull }?.asString ?: fallback
@Composable fun CardBox(title: String, content: @Composable ColumnScope.() -> Unit) { Card(Modifier.fillMaxWidth().padding(vertical = 6.dp)) { Column(Modifier.padding(16.dp)) { Text(title, style = MaterialTheme.typography.titleLarge); Spacer(Modifier.height(8.dp)); content() } } }

@Composable private fun Dashboard(vm: AgriViewModel) { val s by vm.status.collectAsState(); LazyColumn(Modifier.fillMaxSize().padding(16.dp)) { item { Text("AgriDose", style = MaterialTheme.typography.headlineMedium); Text(if (s != null) "● Online" else "● Offline", color = if (s != null) Color(0xFF16836B) else Color.Red) }; item { CardBox("Water tank") { Text("${value(s, "water_litres")} L / ${value(s, "tank_capacity_litres")} L"); Text("Height: ${value(s, "water_height_cm")} cm • ${value(s, "water_percentage", "0")}%"); Text(if (s?.get("tank_full")?.asBoolean == true) "Full" else "Partial") } }; item { CardBox("Machine status") { Text("${value(s, "connection_mode")} • ${value(s, "ip_address")}"); Text("Automatic dosing: ${if (s?.get("automatic_dosing_enabled")?.asBoolean == true) "Enabled" else "Disabled"}"); Text("Schedule: ${value(s, "schedule_mode")}"); Text("Next trigger: ${value(s, "next_trigger_epoch")}"); Text("Sensor: ${if (s?.get("sensor_error")?.asBoolean == true) "Error / recovering" else "Valid"}") } }; item { Button(onClick = { vm.action { a, h -> a.stop(h) } }, colors = ButtonDefaults.buttonColors(containerColor = Color(0xFFB3261E)), modifier = Modifier.fillMaxWidth()) { Text("EMERGENCY STOP") } }; item { if (s?.get("reconciliation_required")?.asBoolean == true || s?.get("transaction_pending")?.asBoolean == true) CardBox("Action required") { Text("Interrupted dosing requires manual reconciliation before automation can resume.") } } } }

@Composable private fun Medicine(vm: AgriViewModel, name: String) { val s by vm.status.collectAsState(); val medicine = s?.getAsJsonObject(name); var dose by remember { mutableStateOf(value(medicine, "dose_ml_per_litre", "")) }; var stock by remember { mutableStateOf("") }; val title = name.uppercase(); LazyColumn(Modifier.fillMaxSize().padding(16.dp)) { item { CardBox(title) { Text("Stock: ${value(medicine, "remaining_stock_ml")} ml"); Text("Estimated days: ${value(medicine, "estimated_days_remaining", "Not configured")}"); Text("Dispensed today: ${value(medicine, "dispensed_today_ml")} ml"); OutlinedTextField(dose, { dose = it }, label = { Text("Dosage (ml/L)") }, singleLine = true); Button(onClick = { val body = JsonObject().apply { addProperty("dose_ml_per_litre", dose.toFloatOrNull() ?: 0f) }; vm.action { a, h -> if (name == "vazz") a.vazz(h, body) else a.acidac(h, body) } }) { Text("Save dosage") }; OutlinedTextField(stock, { stock = it }, label = { Text("Refill quantity (ml)") }, singleLine = true); Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) { Button(onClick = { val body = JsonObject().apply { addProperty("quantity_ml", stock.toFloatOrNull() ?: 0f); addProperty("mode", "add") }; vm.action { a, h -> if (name == "vazz") a.vazzRefill(h, body) else a.acidacRefill(h, body) } }) { Text("Add") }; Button(onClick = { val body = JsonObject().apply { addProperty("quantity_ml", stock.toFloatOrNull() ?: 0f); addProperty("mode", "replace") }; vm.action { a, h -> if (name == "vazz") a.vazzRefill(h, body) else a.acidacRefill(h, body) } }) { Text("Replace") } } } } } }

@Composable private fun Settings(vm: AgriViewModel) { val c by vm.config.collectAsState(); var height by remember { mutableStateOf(value(c, "tank_height_cm", "18")) }; var radius by remember { mutableStateOf(value(c, "tank_radius_cm", "4")) }; var bottom by remember { mutableStateOf(value(c, "sensor_bottom_distance_cm", "25.5")) }; var hours by remember { mutableStateOf(value(c, "refill_hours", "24")) }; LazyColumn(Modifier.fillMaxSize().padding(16.dp)) { item { CardBox("Advanced settings") { OutlinedTextField(height, { height = it }, label = { Text("Tank height (cm)") }); OutlinedTextField(radius, { radius = it }, label = { Text("Tank radius (cm)") }); OutlinedTextField(bottom, { bottom = it }, label = { Text("Sensor-to-bottom (cm)") }); OutlinedTextField(hours, { hours = it }, label = { Text("Standard interval (hours)") }); Button(onClick = { val body = JsonObject().apply { addProperty("tank_shape", "cylindrical"); addProperty("tank_height_cm", height.toFloatOrNull() ?: 18f); addProperty("tank_radius_cm", radius.toFloatOrNull() ?: 4f); addProperty("sensor_bottom_distance_cm", bottom.toFloatOrNull() ?: 25.5f); addProperty("refill_hours", hours.toIntOrNull() ?: 24) }; vm.action { a, h -> a.updateConfig(h, body) } }) { Text("Save settings") } } }; item { CardBox("Clock and safety") { Button(onClick = { val body = JsonObject().apply { addProperty("epoch", System.currentTimeMillis() / 1000) }; vm.action { a, h -> a.time(h, body) } }) { Text("Synchronize device clock") }; Text("Automation remains controlled by the ESP8266 safety checks.") } } } }

@Composable private fun Logs(vm: AgriViewModel) { var files by remember { mutableStateOf(listOf<String>()) }; var message by remember { mutableStateOf("Load logs from device") }; Column(Modifier.fillMaxSize().padding(16.dp)) { Text("Operational logs", style = MaterialTheme.typography.headlineSmall); Button(onClick = { vm.action { a, h -> val result = a.logs(h, 0); files = result["files"]?.asJsonArray?.map { it.asJsonObject["name"].asString } ?: emptyList(); message = "${files.size} files available"; result } }, modifier = Modifier.fillMaxWidth()) { Text("Refresh logs") }; Text(message, Modifier.padding(vertical = 12.dp)); LazyColumn { items(files) { Text(it, Modifier.fillMaxWidth().padding(8.dp)) } } } }
