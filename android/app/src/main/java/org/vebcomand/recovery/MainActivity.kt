// SPDX-License-Identifier: GPL-2.0-or-later

package org.vebcomand.recovery

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.text.InputType
import android.view.Gravity
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.TextView
import java.io.File
import java.io.FileOutputStream
import java.util.concurrent.Executors

class MainActivity : Activity() {
    private val worker = Executors.newSingleThreadExecutor()
    private lateinit var status: TextView
    private var inputFile: File? = null
    private var recoveredFile: File? = null
    private var inputName = "audio"
    private var rawMode = false
    private var rawSettings: RawSettings? = null

    private data class RawSettings(
        val encoding: Int,
        val channels: Int,
        val sampleRate: Int,
        val bits: Int,
        val offset: Long,
        val bigEndian: Boolean,
    )

    companion object {
        private const val REQUEST_INPUT = 101
        private const val REQUEST_OUTPUT = 102
        private const val BUFFER_SIZE = 1024 * 1024

        init {
            System.loadLibrary("recovery")
        }
    }

    private external fun inspectWav(inputPath: String): String
    private external fun recoverWav(inputPath: String, outputPath: String): String
    private external fun inspectRaw(
        inputPath: String,
        encoding: Int,
        channels: Int,
        sampleRate: Int,
        bitsPerSample: Int,
        offset: Long,
        bigEndian: Boolean,
    ): String
    private external fun recoverRaw(
        inputPath: String,
        outputPath: String,
        encoding: Int,
        channels: Int,
        sampleRate: Int,
        bitsPerSample: Int,
        offset: Long,
        bigEndian: Boolean,
    ): String

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        title = getString(R.string.app_name)
        buildScreen()
    }

    override fun onDestroy() {
        worker.shutdownNow()
        inputFile?.delete()
        recoveredFile?.delete()
        super.onDestroy()
    }

    private fun buildScreen() {
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(24, 32, 24, 24)
        }
        val heading = TextView(this).apply {
            text = "Veb Comand Recovery"
            textSize = 26f
        }
        content.addView(heading)
        content.addView(TextView(this).apply {
            text = "Recovery runs on this device. The original file is not changed."
            textSize = 16f
            setPadding(0, 12, 0, 20)
        })

        content.addView(actionButton("Recover WAV / RF64") {
            rawMode = false
            openInputPicker()
        })
        content.addView(actionButton("Recover headerless RAW audio") {
            rawMode = true
            openInputPicker()
        })
        status = TextView(this).apply {
            text = "Choose a damaged WAV file or headerless RAW audio."
            textSize = 15f
            setPadding(0, 24, 0, 0)
            gravity = Gravity.START
        }
        content.addView(status)

        val scroll = ScrollView(this).apply { addView(content) }
        setContentView(scroll)
    }

    private fun actionButton(label: String, action: () -> Unit) =
        Button(this).apply {
            text = label
            setOnClickListener { action() }
        }

    private fun openInputPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            addFlags(
                Intent.FLAG_GRANT_READ_URI_PERMISSION or
                    Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION,
            )
        }
        startActivityForResult(intent, REQUEST_INPUT)
    }

    @Deprecated("Uses the platform document picker for Android API 31+.")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK || data?.data == null) {
            if (requestCode == REQUEST_OUTPUT) {
                recoveredFile?.delete()
                recoveredFile = null
                inputFile?.delete()
                inputFile = null
                rawSettings = null
                status.text = "Saving the recovered copy was cancelled."
            }
            return
        }
        when (requestCode) {
            REQUEST_INPUT -> {
                try {
                    contentResolver.takePersistableUriPermission(
                        data.data!!,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION,
                    )
                } catch (_: SecurityException) {
                    // Some document providers grant only temporary read access.
                }
                stageInput(data.data!!)
            }
            REQUEST_OUTPUT -> exportRecoveredCopy(data.data!!)
        }
    }

    private fun stageInput(uri: Uri) {
        status.text = "Copying the selected file to private temporary storage..."
        val staged = File(cacheDir, "source-${System.nanoTime()}.bin")
        worker.execute {
            try {
                val source = requireNotNull(contentResolver.openInputStream(uri)) {
                    "Could not open the selected audio file."
                }
                source.use { input ->
                    FileOutputStream(staged).use { destination ->
                        input.copyTo(destination, BUFFER_SIZE)
                    }
                }
                val name = queryDisplayName(uri)
                runOnUiThread {
                    inputFile?.delete()
                    inputFile = staged
                    inputName = name.substringBeforeLast('.', name)
                    if (rawMode) showRawSettings()
                    else inspectAndConfirm(null)
                }
            } catch (error: Exception) {
                staged.delete()
                showError("Could not read the selected file: ${error.message}")
            }
        }
    }

    private fun queryDisplayName(uri: Uri): String {
        contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME),
            null, null, null)?.use { cursor ->
            if (cursor.moveToFirst()) {
                val index = cursor.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME)
                if (index >= 0) return cursor.getString(index)
            }
        }
        return "audio"
    }

    private fun showRawSettings() {
        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(24, 8, 24, 0)
        }
        fun numberField(label: String, value: String): EditText {
            panel.addView(TextView(this).apply { text = label })
            return EditText(this).apply {
                inputType = InputType.TYPE_CLASS_NUMBER
                setText(value)
                panel.addView(this)
            }
        }

        panel.addView(TextView(this).apply {
            text = "These are assumptions, not recovered metadata. Preview will be added in a later mobile update."
        })
        val encoding = Spinner(this).apply {
            adapter = ArrayAdapter(
                this@MainActivity,
                android.R.layout.simple_spinner_dropdown_item,
                listOf("PCM integer", "IEEE float"),
            )
        }
        panel.addView(encoding)
        val bits = Spinner(this).apply {
            adapter = ArrayAdapter(
                this@MainActivity,
                android.R.layout.simple_spinner_dropdown_item,
                listOf("8", "16", "24", "32", "64"),
            )
            setSelection(1)
        }
        panel.addView(TextView(this).apply { text = "Bit depth" })
        panel.addView(bits)
        val channels = numberField("Channels", "1")
        val rate = numberField("Sample rate (Hz)", "44100")
        val offset = numberField("Skip bytes at start", "0")
        val bigEndian = CheckBox(this).apply {
            text = "Big-endian samples"
        }
        panel.addView(bigEndian)

        AlertDialog.Builder(this)
            .setTitle("RAW audio settings")
            .setView(ScrollView(this).apply { addView(panel) })
            .setNegativeButton("Cancel") { _, _ -> discardInput() }
            .setPositiveButton("Inspect", null)
            .create()
            .also { dialog ->
                dialog.setOnShowListener {
                    dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                        try {
                            val parsed = RawSettings(
                                encoding = if (encoding.selectedItemPosition == 0) 1 else 3,
                                channels = channels.text.toString().toInt(),
                                sampleRate = rate.text.toString().toInt(),
                                bits = bits.selectedItem.toString().toInt(),
                                offset = offset.text.toString().toLong(),
                                bigEndian = bigEndian.isChecked,
                            )
                            require(parsed.channels in 1..32 && parsed.sampleRate > 0 &&
                                parsed.offset >= 0) { "Enter valid audio settings." }
                            rawSettings = parsed
                            dialog.dismiss()
                            inspectAndConfirm(parsed)
                        } catch (error: Exception) {
                            showError("Invalid RAW settings: ${error.message}")
                        }
                    }
                }
                dialog.show()
            }
    }

    private fun inspectAndConfirm(settings: RawSettings?) {
        val source = inputFile ?: return
        status.text = "Inspecting the audio file..."
        worker.execute {
            try {
                val summary = if (settings == null) {
                    inspectWav(source.absolutePath)
                } else {
                    inspectRaw(
                        source.absolutePath, settings.encoding, settings.channels,
                        settings.sampleRate, settings.bits, settings.offset,
                        settings.bigEndian,
                    )
                }
                runOnUiThread {
                    AlertDialog.Builder(this)
                        .setTitle("Review recovery")
                        .setMessage("$summary\n\nContinue and save a separate recovered copy?")
                        .setNegativeButton("Cancel") { _, _ -> discardInput() }
                        .setPositiveButton("Continue") { _, _ -> recoverToTemporaryFile() }
                        .show()
                }
            } catch (error: Exception) {
                showError("Inspection failed: ${error.message}")
            }
        }
    }

    private fun chooseOutput() {
        val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "audio/wav"
            putExtra(Intent.EXTRA_TITLE, "${inputName}_recovered.wav")
        }
        startActivityForResult(intent, REQUEST_OUTPUT)
    }

    private fun recoverToTemporaryFile() {
        val source = inputFile ?: return
        val settings = rawSettings
        val recovered = File(cacheDir, "recovered-${System.nanoTime()}.wav")
        status.text = "Recovering audio. Large files may take some time..."
        worker.execute {
            try {
                val summary = if (settings == null) {
                    recoverWav(source.absolutePath, recovered.absolutePath)
                } else {
                    recoverRaw(
                        source.absolutePath, recovered.absolutePath,
                        settings.encoding, settings.channels, settings.sampleRate,
                        settings.bits, settings.offset, settings.bigEndian,
                    )
                }
                runOnUiThread {
                    recoveredFile = recovered
                    status.text = "Recovery completed. Choose where to save the copy.\n\n$summary"
                    chooseOutput()
                }
            } catch (error: Exception) {
                recovered.delete()
                source.delete()
                inputFile = null
                rawSettings = null
                showError("Recovery failed: ${error.message}")
            }
        }
    }

    private fun exportRecoveredCopy(destinationUri: Uri) {
        val source = recoveredFile ?: return
        worker.execute {
            try {
                val destination = requireNotNull(
                    contentResolver.openOutputStream(destinationUri, "w"),
                ) { "Could not open the output destination." }
                destination.use { output ->
                    source.inputStream().use { input ->
                        input.copyTo(output, BUFFER_SIZE)
                    }
                    output.flush()
                }
                runOnUiThread {
                    status.text = "Recovery completed. Listen to the copy and check it before relying on it."
                }
            } catch (error: Exception) {
                showError("Could not save the recovered copy: ${error.message}")
            } finally {
                source.delete()
                inputFile?.delete()
                recoveredFile = null
                inputFile = null
                rawSettings = null
            }
        }
    }

    private fun showError(message: String) {
        runOnUiThread {
            status.text = message
            AlertDialog.Builder(this)
                .setTitle("Recovery error")
                .setMessage(message)
                .setPositiveButton("OK", null)
                .show()
        }
    }

    private fun discardInput() {
        inputFile?.delete()
        inputFile = null
        rawSettings = null
        status.text = "Recovery cancelled. No output file was created."
    }
}
