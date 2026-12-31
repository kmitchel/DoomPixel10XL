package com.id.doom

import android.content.Context
import android.net.Uri
import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.zip.ZipInputStream

class WadManager(private val context: Context) {

    companion object {
        private const val TAG = "WadManager"
        private const val DEFAULT_WAD = "doom1.wad"
        private const val PREFS_NAME = "doom_wad_prefs"
        private const val KEY_ACTIVE_WAD = "active_wad_name"
        private const val MAX_TEXPACK_BYTES = 256L * 1024L * 1024L // 256 MiB
        private const val MAX_TEXPACK_ENTRIES = 5000
        private val ALLOWED_TEXPACK_EXTS = setOf("png", "jpg", "jpeg", "webp", "json", "txt")
        private val TEXPACK_SUBDIRS = setOf("walls", "flats", "sprites")
    }

    private val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    val wadDirectory: File
        get() = File(context.filesDir, "wads").apply { if (!exists()) mkdirs() }

    val saveDirectory: File
        get() = File(context.filesDir, "saves").apply { if (!exists()) mkdirs() }

    private val texpacksRoot: File
        get() = File(context.filesDir, "texpacks").apply { if (!exists()) mkdirs() }

    val texpackDirectory: File
        get() = File(texpacksRoot, "active").apply { if (!exists()) mkdirs() }

    fun hasCustomTexturePack(): Boolean {
        val active = File(texpacksRoot, "active")
        if (!active.exists() || !active.isDirectory) return false
        return active.listFiles()?.isNotEmpty() == true
    }

    /**
     * Imports a custom texture pack ZIP into internal storage (texpacks/active).
     * Extracts safely into a staging directory with Zip Slip checks, entry/size caps,
     * and extension allow-listing, unwraps an optional single top-level directory,
     * and atomically swaps the result into place.
     */
    fun importTexturePackZip(uri: Uri, displayName: String?): Boolean {
        val root = texpacksRoot
        val stagingDir = File(root, "_staging")
        val activeDir = File(root, "active")
        val backupDir = File(root, "_backup")
        val label = displayName ?: uri.lastPathSegment ?: "texpack.zip"

        return try {
            if (stagingDir.exists()) stagingDir.deleteRecursively()
            if (!stagingDir.mkdirs()) {
                Log.e(TAG, "Failed to create texture pack staging dir: ${stagingDir.absolutePath}")
                return false
            }

            val stagingCanonical = stagingDir.canonicalPath
            val stagingPrefix = if (stagingCanonical.endsWith(File.separator)) {
                stagingCanonical
            } else {
                stagingCanonical + File.separator
            }

            var entryCount = 0
            var totalBytes = 0L
            var extractedFiles = 0
            var skippedEntries = 0
            val copyBuf = ByteArray(16 * 1024)

            val inputStream = context.contentResolver.openInputStream(uri) ?: run {
                Log.e(TAG, "Failed to open input stream for texture pack: $label")
                stagingDir.deleteRecursively()
                return false
            }

            inputStream.use { rawIn ->
                ZipInputStream(rawIn).use { zis ->
                    while (true) {
                        val entry = zis.nextEntry ?: break
                        entryCount++
                        if (entryCount > MAX_TEXPACK_ENTRIES) {
                            Log.e(TAG, "Texture pack $label exceeds max entry count ($MAX_TEXPACK_ENTRIES)")
                            stagingDir.deleteRecursively()
                            return false
                        }

                        val rawName = entry.name ?: ""
                        if (rawName.isBlank() || rawName.contains('\u0000')) {
                            Log.e(TAG, "Texture pack $label contains invalid entry name")
                            stagingDir.deleteRecursively()
                            return false
                        }

                        val outFile = File(stagingDir, rawName)
                        val outCanonical = outFile.canonicalPath
                        if (outCanonical != stagingCanonical && !outCanonical.startsWith(stagingPrefix)) {
                            Log.e(TAG, "Rejected Zip Slip entry in $label: $rawName")
                            stagingDir.deleteRecursively()
                            return false
                        }

                        if (entry.isDirectory) {
                            zis.closeEntry()
                            continue
                        }

                        // Skip macOS metadata entries
                        if (rawName.startsWith("__MACOSX/") || outFile.name.startsWith("._")) {
                            skippedEntries++
                            zis.closeEntry()
                            continue
                        }

                        val ext = outFile.extension.lowercase()
                        if (ext !in ALLOWED_TEXPACK_EXTS) {
                            skippedEntries++
                            zis.closeEntry()
                            continue
                        }

                        val parent = outFile.parentFile
                        if (parent != null && !parent.exists() && !parent.mkdirs()) {
                            Log.e(TAG, "Failed to create directory for texture pack entry: ${parent.absolutePath}")
                            stagingDir.deleteRecursively()
                            return false
                        }

                        FileOutputStream(outFile).use { fos ->
                            while (true) {
                                val read = zis.read(copyBuf)
                                if (read < 0) break
                                totalBytes += read
                                if (totalBytes > MAX_TEXPACK_BYTES) {
                                    Log.e(TAG, "Texture pack $label exceeds max uncompressed size ($MAX_TEXPACK_BYTES bytes)")
                                    fos.close()
                                    stagingDir.deleteRecursively()
                                    return false
                                }
                                fos.write(copyBuf, 0, read)
                            }
                        }

                        extractedFiles++
                        zis.closeEntry()
                    }
                }
            }

            if (extractedFiles == 0) {
                Log.e(TAG, "Texture pack $label contained no valid texture/manifest files")
                stagingDir.deleteRecursively()
                return false
            }

            // Support packs with walls/flats/sprites at root or wrapped in a single top-level directory
            val sourceDir = resolveTexpackRoot(stagingDir)
            if (sourceDir == null) {
                Log.e(TAG, "Texture pack $label does not contain walls/, flats/, or sprites/ directories")
                stagingDir.deleteRecursively()
                return false
            }

            if (backupDir.exists()) backupDir.deleteRecursively()
            val hadActive = activeDir.exists()
            if (hadActive && !moveDir(activeDir, backupDir)) {
                Log.e(TAG, "Failed to back up existing active texture pack")
                stagingDir.deleteRecursively()
                return false
            }

            if (!moveDir(sourceDir, activeDir)) {
                Log.e(TAG, "Failed to promote staged texture pack into active directory")
                if (hadActive && backupDir.exists()) {
                    moveDir(backupDir, activeDir)
                }
                stagingDir.deleteRecursively()
                return false
            }

            if (backupDir.exists()) backupDir.deleteRecursively()
            if (stagingDir.exists()) stagingDir.deleteRecursively()

            Log.i(
                TAG,
                "Imported texture pack '$label': $extractedFiles files, $totalBytes bytes, $skippedEntries skipped -> ${activeDir.absolutePath}"
            )
            true
        } catch (e: Exception) {
            Log.e(TAG, "Failed to import texture pack '$label'", e)
            if (stagingDir.exists()) stagingDir.deleteRecursively()
            false
        }
    }

    private fun resolveTexpackRoot(stagingDir: File): File? {
        val children = stagingDir.listFiles() ?: return null
        val hasTopLevelCategory = children.any { it.isDirectory && it.name.lowercase() in TEXPACK_SUBDIRS }
        if (hasTopLevelCategory) return stagingDir

        val dirs = children.filter { it.isDirectory && !it.name.startsWith(".") }
        val files = children.filter { it.isFile && !it.name.startsWith(".") }
        if (dirs.size == 1 && files.isEmpty()) {
            val inner = dirs[0]
            val innerChildren = inner.listFiles() ?: return null
            if (innerChildren.any { it.isDirectory && it.name.lowercase() in TEXPACK_SUBDIRS }) {
                return inner
            }
        }
        return null
    }

    private fun moveDir(src: File, dst: File): Boolean {
        return try {
            Files.move(
                src.toPath(),
                dst.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE
            )
            true
        } catch (e: AtomicMoveNotSupportedException) {
            try {
                Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
                true
            } catch (e2: Exception) {
                Log.e(TAG, "Fallback move failed: ${src.name} -> ${dst.name}", e2)
                false
            }
        } catch (e: Exception) {
            Log.e(TAG, "Move failed: ${src.name} -> ${dst.name}", e)
            false
        }
    }

    /**
     * Removes any imported custom texture pack so the engine reverts to bundled APK assets.
     */
    fun clearCustomTexturePack(): Boolean {
        return try {
            val activeDir = File(texpacksRoot, "active")
            if (activeDir.exists()) {
                if (!activeDir.deleteRecursively()) {
                    Log.e(TAG, "Failed to delete custom texture pack directory")
                    return false
                }
            }
            activeDir.mkdirs()
            Log.i(TAG, "Cleared custom texture pack; reverted to bundled APK assets")
            true
        } catch (e: Exception) {
            Log.e(TAG, "Error clearing custom texture pack", e)
            false
        }
    }

    /**
     * Checks the IWAD container bounds and the presence of key resource names.
     * This does not validate lump contents or guarantee that the engine can load the file.
     * Enforces:
     * - Minimum size of 12 bytes
     * - Magic header is strictly "IWAD" (stand-alone base game container)
     * - Bounded lump count (50 to 50,000; bounds memory consumption on UI thread)
     * - Lump directory bounds within file size
     * - Validates individual lump offsets and lengths
     * - Requires mandatory base-game resources: PLAYPAL, COLORMAP, PNAMES, and at least one mission map (E1M1 or MAP01)
     */
    fun isValidWadFile(file: File): Boolean {
        if (!file.exists() || !file.isFile) return false
        val fileLength = file.length()
        if (fileLength < 12L) return false

        return try {
            RandomAccessFile(file, "r").use { raf ->
                val header = ByteArray(12)
                raf.readFully(header)

                val magic = String(header, 0, 4, Charsets.US_ASCII)
                if (magic != "IWAD") {
                    Log.w(TAG, "File ${file.name} is not an IWAD (magic: '$magic')")
                    return false
                }

                val buf = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN)
                val numLumps = buf.getInt(4)
                val infoTableOfs = buf.getInt(8)

                if (numLumps < 50 || numLumps > 50000) {
                    Log.w(TAG, "File ${file.name} invalid lump count: $numLumps")
                    return false
                }
                if (infoTableOfs < 12) {
                    Log.w(TAG, "File ${file.name} invalid directory offset: $infoTableOfs")
                    return false
                }
                val dirBytes = numLumps.toLong() * 16L
                val dirEnd = infoTableOfs.toLong() + dirBytes
                if (dirEnd > fileLength) {
                    Log.w(TAG, "File ${file.name} directory extends beyond EOF: $dirEnd > $fileLength")
                    return false
                }

                // Read lump directory entries to check required base-game resources
                raf.seek(infoTableOfs.toLong())
                val dirBuffer = ByteArray(dirBytes.toInt())
                raf.readFully(dirBuffer)
                val dirWrap = ByteBuffer.wrap(dirBuffer).order(ByteOrder.LITTLE_ENDIAN)

                var hasPlaypal = false
                var hasColormap = false
                var hasPnames = false
                var hasMap = false

                for (i in 0 until numLumps) {
                    val entryOffset = i * 16
                    val lumpPos = dirWrap.getInt(entryOffset).toLong() and 0xFFFFFFFFL
                    val lumpSize = dirWrap.getInt(entryOffset + 4).toLong() and 0xFFFFFFFFL

                    if (lumpPos + lumpSize > fileLength) {
                        Log.w(TAG, "File ${file.name} lump $i ($lumpPos + $lumpSize) extends beyond EOF ($fileLength)")
                        return false
                    }

                    val nameBytes = ByteArray(8)
                    System.arraycopy(dirBuffer, entryOffset + 8, nameBytes, 0, 8)
                    val zeroIdx = nameBytes.indexOf(0.toByte())
                    val lumpName = if (zeroIdx >= 0) {
                        String(nameBytes, 0, zeroIdx, Charsets.US_ASCII).trim()
                    } else {
                        String(nameBytes, Charsets.US_ASCII).trim()
                    }.uppercase()

                    when (lumpName) {
                        "PLAYPAL" -> hasPlaypal = true
                        "COLORMAP" -> hasColormap = true
                        "PNAMES" -> hasPnames = true
                        "E1M1", "MAP01" -> hasMap = true
                    }
                }

                if (!hasPlaypal || !hasColormap || !hasPnames || !hasMap) {
                    Log.w(TAG, "File ${file.name} missing essential base resources: PLAYPAL=$hasPlaypal, COLORMAP=$hasColormap, PNAMES=$hasPnames, MAP=$hasMap")
                    return false
                }

                true
            }
        } catch (e: Exception) {
            Log.e(TAG, "Error validating WAD file ${file.name}", e)
            false
        }
    }

    /**
     * Unconditionally restores a pristine copy of bundled shareware doom1.wad from APK assets.
     */
    fun forceRestoreDefaultWad(): String {
        val defaultFile = File(wadDirectory, DEFAULT_WAD)
        if (defaultFile.exists()) {
            defaultFile.delete()
        }
        context.assets.open("wads/$DEFAULT_WAD").use { input ->
            FileOutputStream(defaultFile).use { output ->
                input.copyTo(output)
            }
        }
        setActiveWadName(DEFAULT_WAD)
        Log.i(TAG, "Force-restored clean bundled $DEFAULT_WAD (${defaultFile.length()} bytes)")
        return defaultFile.absolutePath
    }

    /**
     * Ensures default shareware doom1.wad exists in app internal storage
     * and returns the currently active IWAD path.
     * Safely validates the active WAD and reverts to doom1.wad if corrupted or invalid.
     */
    fun setupDefaultWad(): String {
        val defaultFile = File(wadDirectory, DEFAULT_WAD)
        if (!defaultFile.exists() || !isValidWadFile(defaultFile)) {
            Log.i(TAG, "Extracting bundled $DEFAULT_WAD from assets...")
            if (defaultFile.exists()) {
                defaultFile.delete()
            }
            context.assets.open("wads/$DEFAULT_WAD").use { input ->
                FileOutputStream(defaultFile).use { output ->
                    input.copyTo(output)
                }
            }
            Log.i(TAG, "Extracted $DEFAULT_WAD (${defaultFile.length()} bytes)")
        }

        val activeName = prefs.getString(KEY_ACTIVE_WAD, DEFAULT_WAD) ?: DEFAULT_WAD
        val activeFile = File(wadDirectory, activeName)
        return if (isValidWadFile(activeFile)) {
            activeFile.absolutePath
        } else {
            Log.w(TAG, "Active WAD '$activeName' is invalid or missing essential resources, reverting to $DEFAULT_WAD")
            setActiveWadName(DEFAULT_WAD)
            defaultFile.absolutePath
        }
    }

    fun getActiveWadName(): String {
        return prefs.getString(KEY_ACTIVE_WAD, DEFAULT_WAD) ?: DEFAULT_WAD
    }

    fun setActiveWadName(fileName: String) {
        prefs.edit().putString(KEY_ACTIVE_WAD, fileName).apply()
    }

    fun listInstalledWads(): List<File> {
        return wadDirectory.listFiles { file ->
            file.isFile && file.name.endsWith(".wad", ignoreCase = true) && isValidWadFile(file)
        }?.sortedBy { it.name.lowercase() } ?: emptyList()
    }

    /**
     * Imports a user-selected WAD file via Android Storage Access Framework (SAF).
     * Streams into a temporary file, checks IWAD directory bounds and required resource names,
     * and atomically promotes via atomic filesystem rename without pre-deleting the original.
     * Protects bundled doom1.wad recovery copy from ever being overwritten.
     */
    fun importCustomWad(uri: Uri, displayName: String): String? {
        val sanitized = displayName.replace(Regex("[^a-zA-Z0-9._-]"), "_").trim('_')
        val rawBase = if (sanitized.endsWith(".wad", ignoreCase = true)) sanitized else "$sanitized.wad"
        // Protect bundled doom1.wad from being overwritten by an imported file
        val cleanName = if (rawBase.equals(DEFAULT_WAD, ignoreCase = true)) "custom_doom1.wad" else rawBase

        val tmpFile = File(wadDirectory, "$cleanName.tmp")
        val destFile = File(wadDirectory, cleanName)

        return try {
            if (tmpFile.exists()) {
                tmpFile.delete()
            }
            context.contentResolver.openInputStream(uri)?.use { input ->
                FileOutputStream(tmpFile).use { output ->
                    input.copyTo(output)
                }
            } ?: run {
                Log.e(TAG, "Failed to open input stream for $uri")
                return null
            }

            if (!isValidWadFile(tmpFile)) {
                Log.e(TAG, "Imported file $displayName is not a valid DOOM IWAD. Deleting temporary file.")
                tmpFile.delete()
                return null
            }

            // Atomic filesystem move: replaces destFile in a single POSIX rename syscall without deletion gap
            try {
                Files.move(
                    tmpFile.toPath(),
                    destFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE
                )
            } catch (e: AtomicMoveNotSupportedException) {
                // Fallback to standard replace if filesystem does not support atomic move
                Files.move(
                    tmpFile.toPath(),
                    destFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING
                )
            }

            setActiveWadName(destFile.name)
            Log.i(TAG, "Successfully imported and validated custom IWAD: ${destFile.absolutePath}")
            destFile.absolutePath
        } catch (e: Exception) {
            Log.e(TAG, "Failed to import custom WAD: $displayName", e)
            if (tmpFile.exists()) {
                tmpFile.delete()
            }
            null
        }
    }

    data class QuarantinedSaveSlot(
        val file: File,
        val sourceBucket: String,
        val slotIndex: Int,
        val description: String
    )

    private fun readSaveDescription(file: File): String {
        return try {
            RandomAccessFile(file, "r").use { raf ->
                val len = minOf(24, raf.length().toInt())
                if (len <= 0) return "Saved Game"
                val bytes = ByteArray(len)
                raf.readFully(bytes)
                val zeroIdx = bytes.indexOf(0.toByte())
                val raw = if (zeroIdx >= 0) {
                    String(bytes, 0, zeroIdx, Charsets.US_ASCII)
                } else {
                    String(bytes, Charsets.US_ASCII)
                }.trim()
                raw.ifBlank { "Saved Game" }
            }
        } catch (e: Exception) {
            "Saved Game"
        }
    }

    /**
     * Lists all quarantined save slots from _recovered_v133 and _recovered_pre133.
     */
    fun listQuarantinedSaves(): List<QuarantinedSaveSlot> {
        val saveTopDir = File(saveDirectory, "savegames")
        val buckets = listOf(
            "_recovered_v133" to "v1.3.3 (doom.wad)",
            "_recovered_pre133" to "pre-v1.3.3 (.savegame)"
        )
        val result = mutableListOf<QuarantinedSaveSlot>()
        for ((dirName, label) in buckets) {
            val dir = File(saveTopDir, dirName)
            if (!dir.exists() || !dir.isDirectory) continue
            for (slot in 0..5) {
                val f = File(dir, "doomsav$slot.dsg")
                if (f.exists() && f.isFile && f.length() >= 24L) {
                    val desc = readSaveDescription(f)
                    result.add(QuarantinedSaveSlot(f, label, slot, desc))
                }
            }
        }
        return result
    }

    fun getTargetSaveFile(wadName: String, slotIndex: Int): File {
        val wadSaveDir = File(File(saveDirectory, "savegames"), wadName).apply { if (!exists()) mkdirs() }
        return File(wadSaveDir, "doomsav$slotIndex.dsg")
    }

    /**
     * Restores a quarantined save slot into the chosen IWAD's save directory and slot index,
     * preserving the quarantined original and optionally backing up any existing destination slot.
     */
    fun restoreQuarantinedSave(
        item: QuarantinedSaveSlot,
        targetWadName: String,
        targetSlotIndex: Int,
        backupExisting: Boolean
    ): Boolean {
        return try {
            val wadSaveDir = File(File(saveDirectory, "savegames"), targetWadName).apply { if (!exists()) mkdirs() }
            val destFile = File(wadSaveDir, "doomsav$targetSlotIndex.dsg")

            if (destFile.exists() && backupExisting) {
                val backupFile = File(wadSaveDir, "doomsav$targetSlotIndex.bak_${System.currentTimeMillis()}.dsg")
                Files.copy(destFile.toPath(), backupFile.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }

            val tmpFile = File(wadSaveDir, "doomsav$targetSlotIndex.dsg.tmp")
            Files.copy(item.file.toPath(), tmpFile.toPath(), StandardCopyOption.REPLACE_EXISTING)
            try {
                Files.move(
                    tmpFile.toPath(),
                    destFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE
                )
            } catch (e: AtomicMoveNotSupportedException) {
                Files.move(
                    tmpFile.toPath(),
                    destFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING
                )
            }
            Log.i(TAG, "Restored ${item.file.name} (${item.sourceBucket}) -> $targetWadName/doomsav$targetSlotIndex.dsg")
            true
        } catch (e: Exception) {
            Log.e(TAG, "Failed to restore quarantined save", e)
            false
        }
    }

    /**
     * Exports a save file to a user-chosen document URI via Storage Access Framework.
     */
    fun exportSaveToUri(saveFile: File, destUri: Uri): Boolean {
        return try {
            context.contentResolver.openOutputStream(destUri)?.use { out ->
                saveFile.inputStream().use { input ->
                    input.copyTo(out)
                }
            } != null
        } catch (e: Exception) {
            Log.e(TAG, "Failed to export save ${saveFile.name} to $destUri", e)
            false
        }
    }
}
