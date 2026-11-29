package com.camtransmitter.record

import android.annotation.SuppressLint
import android.content.ContentResolver
import android.content.ContentUris
import android.content.ContentValues
import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.ParcelFileDescriptor
import android.provider.MediaStore
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 相册那边的三个动作：建 pending 行、发布、删掉。
 *
 * **只在录制线程 / 清理线程上调用**，主线程和编码器线程一次都不碰。
 *
 * 只走 API 29+ 的分区存储：写自己 insert 的 pending 行**不需要任何存储权限**，
 * 所以 manifest 里没有、也不该出现 `WRITE_EXTERNAL_STORAGE`。
 * API 24–28 由调用方挡掉（见 `StreamPipeline.setSaveVideoLocked`），这里的代码根本不会跑。
 *
 * 用 `EXTERNAL_CONTENT_URI` 而不是 `getContentUri(VOLUME_EXTERNAL_PRIMARY)`：前者从
 * 上古版本就有，在 Q+ 上指向的就是主外部卷，语义相同却不用把整条调用链都标成 API 29。
 */
@SuppressLint("NewApi") // 调用方（StreamPipeline）按 Build.VERSION.SDK_INT >= Q 挡过，见类注释
internal class MediaStoreVideoStore(context: Context) {

    /** 一行还没发布出去的录制：相册暂时看不到它。 */
    class Pending(val uri: Uri, val pfd: ParcelFileDescriptor)

    private val appContext = context.applicationContext

    private val resolver get() = appContext.contentResolver

    /**
     * 建行 + 打开一个可读写的 fd。
     *
     * **必须是 `"rw"`**：MP4 写完之后要回头补 `moov`，只读/只写的 fd 会让
     * `MediaMuxer` 在 `stop()` 里直接失败，留下一个播不了的半成品。
     *
     * 失败返回 null（并保证不留下 pending 行）。调用方把它当成「这一段录不了」，
     * 不是流水线故障。
     */
    fun createPending(displayName: String): Pending? {
        val values = ContentValues().apply {
            put(MediaStore.Video.Media.DISPLAY_NAME, displayName)
            put(MediaStore.Video.Media.MIME_TYPE, MIME)
            put(MediaStore.Video.Media.RELATIVE_PATH, SUBDIR)
            // 写完之前相册里看不到 —— 否则用户会看到一个 0 秒、播不了的文件
            put(MediaStore.Video.Media.IS_PENDING, 1)
        }
        val uri = try {
            resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values)
        } catch (e: Exception) {
            Log.e(TAG, "插入相册行失败：${e.javaClass.simpleName}: ${e.message}")
            null
        } ?: return null

        val pfd = try {
            resolver.openFileDescriptor(uri, "rw")
        } catch (e: Exception) {
            Log.e(TAG, "打开相册文件失败：${e.javaClass.simpleName}: ${e.message}")
            null
        }
        if (pfd == null) {
            discard(uri)
            return null
        }
        return Pending(uri, pfd)
    }

    /** 把 pending 行发布出去。**必须等 muxer release、fd close 之后**再调。 */
    fun publish(uri: Uri): Boolean {
        return try {
            val values = ContentValues().apply {
                put(MediaStore.Video.Media.IS_PENDING, 0)
            }
            resolver.update(uri, values, null, null) > 0
        } catch (e: Exception) {
            Log.e(TAG, "发布相册行失败：${e.javaClass.simpleName}: ${e.message}")
            false
        }
    }

    /** 丢掉一行（写失败、空文件、发布失败都走这里）。吞掉异常：这已经是收尾路径。 */
    fun discard(uri: Uri) {
        try {
            resolver.delete(uri, null, null)
        } catch (e: Exception) {
            Log.w(TAG, "删除相册行失败：${e.message}")
        }
    }

    companion object {
        private const val TAG = "MediaStoreVideo"

        private const val MIME = "video/mp4"

        /** 相册里的目录。相对 `EXTERNAL_CONTENT_URI`，不要以 `/` 开头。 */
        private const val SUBDIR = "Movies/CamTransmitter"

        /** 文件名前缀，同时也是清理时的匹配模式 —— 两处必须一起改。 */
        const val NAME_PREFIX = "CamTransmitter_"

        private val cleanupStarted = AtomicBoolean(false)

        /**
         * 清掉上次进程被杀时留下的 pending 行。
         *
         * 那些行在相册里本来就看不见，但会一直占着磁盘，而且 `mediaprovider`
         * 也会一直留着一个没有 `moov` 的破文件。**每个进程只做一次**：
         * activity 重建（转屏、深色模式）不该再跑一遍。
         *
         * 时机上安全：`onCreate` 里调用，此刻录制还不可能开始（要等预览面就绪 + 编码器出帧）。
         */
        fun cleanupStalePendingOnce(context: Context) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
            if (!cleanupStarted.compareAndSet(false, true)) return
            val appContext = context.applicationContext
            Thread({
                try {
                    val resolver = appContext.contentResolver
                    // 分区存储下 query 只会返回**本 App** 的行，所以这个条件既是过滤也是护栏
                    val selection =
                        "${MediaStore.Video.Media.IS_PENDING}=1 AND " +
                            "${MediaStore.Video.Media.DISPLAY_NAME} LIKE ?"
                    val args = arrayOf("$NAME_PREFIX%")
                    var count = 0
                    // **必须把 pending 行显式放回来。** Service 层的 MATCH_PENDING 默认是
                    // MATCH_EXCLUDE：普通 query 拿着 `IS_PENDING=1` 去查，条件永远匹配不上，
                    // 结果是一行都不返回 —— 真有残留也清不掉（在这台机器上实测到过）。
                    val bundle = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        Bundle().apply {
                            putString(ContentResolver.QUERY_ARG_SQL_SELECTION, selection)
                            putStringArray(ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS, args)
                            putInt(
                                MediaStore.QUERY_ARG_MATCH_PENDING,
                                MediaStore.MATCH_INCLUDE,
                            )
                        }
                    } else {
                        // API 29 没有 MATCH_PENDING，它的 5 参 query 本来就能查到 pending 行
                        null
                    }
                    val cursor = if (bundle != null) {
                        resolver.query(
                            MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                            arrayOf(MediaStore.Video.Media._ID),
                            bundle,
                            null,
                        )
                    } else {
                        resolver.query(
                            MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                            arrayOf(MediaStore.Video.Media._ID),
                            selection,
                            args,
                            null,
                        )
                    }
                    cursor?.use { c ->
                        val idCol = c.getColumnIndexOrThrow(MediaStore.Video.Media._ID)
                        while (c.moveToNext()) {
                            val uri = ContentUris.withAppendedId(
                                MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                                c.getLong(idCol),
                            )
                            try {
                                if (resolver.delete(uri, null, null) > 0) count++
                            } catch (e: Exception) {
                                Log.w(TAG, "清理残留行 $uri 失败：${e.message}")
                            }
                        }
                    }
                    if (count > 0) Log.i(TAG, "已清理 $count 个残留的未完成录制")
                } catch (e: Exception) {
                    Log.w(TAG, "清理残留 pending 行失败：${e.message}")
                }
            }, "record-cleanup").apply { isDaemon = true }.start()
        }
    }
}
