package com.agridose.app.data

import android.content.Context
import androidx.datastore.preferences.core.*
import androidx.datastore.preferences.preferencesDataStore
import androidx.room.*
import kotlinx.coroutines.flow.first

private val Context.prefs by preferencesDataStore("agridose_preferences")
private val ENDPOINT = stringPreferencesKey("endpoint")
private val AUTH = stringPreferencesKey("auth")

class SecurePreferences(private val context: Context) {
    suspend fun endpoint() = context.prefs.data.first()[ENDPOINT] ?: "http://192.168.4.1/"
    suspend fun auth() = context.prefs.data.first()[AUTH]
    suspend fun save(endpoint: String, auth: String) { context.prefs.edit { it[ENDPOINT] = endpoint.trimEnd('/') + "/"; it[AUTH] = auth } }
}

@Entity(tableName = "device_logs", primaryKeys = ["fileName", "offset"])
data class LogChunk(val fileName: String, val offset: Int, val data: String, val savedAt: Long = System.currentTimeMillis())

@Dao interface LogDao {
    @Insert(onConflict = OnConflictStrategy.REPLACE) suspend fun save(chunk: LogChunk)
    @Query("SELECT * FROM device_logs ORDER BY savedAt DESC") suspend fun all(): List<LogChunk>
}

@Database(entities = [LogChunk::class], version = 1, exportSchema = false)
abstract class AppDatabase : RoomDatabase() {
    abstract fun logs(): LogDao
    companion object {
        @Volatile private var instance: AppDatabase? = null
        fun get(context: Context) = instance ?: synchronized(this) { instance ?: Room.databaseBuilder(context, AppDatabase::class.java, "agridose.db").build().also { instance = it } }
    }
}
