package com.agridose.app.data

import com.google.gson.JsonObject
import retrofit2.http.*

interface EspApi {
    @POST("api/login") suspend fun login(@Header("Authorization") auth: String): JsonObject
    @GET("api/status") suspend fun status(@Header("Authorization") auth: String): JsonObject
    @GET("api/config") suspend fun config(@Header("Authorization") auth: String): JsonObject
    @POST("api/config") suspend fun updateConfig(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/medicine/vazz") suspend fun vazz(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/medicine/acidac") suspend fun acidac(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/medicine/vazz/refill") suspend fun vazzRefill(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/medicine/acidac/refill") suspend fun acidacRefill(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/automation") suspend fun automation(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/schedule/adjust-trigger") suspend fun adjustTrigger(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @POST("api/pump/stop") suspend fun stop(@Header("Authorization") auth: String): JsonObject
    @POST("api/time") suspend fun time(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
    @GET("api/logs") suspend fun logs(@Header("Authorization") auth: String, @Query("offset") offset: Int): JsonObject
    @GET("api/logs/download") suspend fun logChunk(@Header("Authorization") auth: String, @Query("file") file: String, @Query("offset") offset: Int): JsonObject
    @POST("api/logs/sync-completed") suspend fun syncCompleted(@Header("Authorization") auth: String): JsonObject
    @POST("api/recovery") suspend fun recovery(@Header("Authorization") auth: String, @Body body: JsonObject): JsonObject
}
