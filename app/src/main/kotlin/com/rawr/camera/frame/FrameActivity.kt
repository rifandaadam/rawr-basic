package com.rawr.camera.frame

import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.Shader
import android.media.ExifInterface
import android.net.Uri
import android.os.Bundle
import android.provider.MediaStore
import androidx.activity.ComponentActivity
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.i18n.tr
import com.rawr.camera.ui.CaptureTheme
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlin.math.max

// Rawr 17U fork: the Frames screen (photo frames, frame/PhotoFrame.kt). The designs are shown already drawn on the
// last photo taken; a tap uses one, a second tap opens its editor, where what the frame shows is chosen.

class FrameActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent { CaptureTheme { FrameScreen(onExit = ::finish) } }
    }

    companion object {
        fun openIntent(context: Context): Intent = Intent(context, FrameActivity::class.java)
    }
}

private val Ground = Color(0xFF0A0A0C)
private val Card = Color(0xFF17181B)
private val Field = Color(0xFF0E0F11)
private val Line = Color(0xFF2E2F33)
private val Red = Color(0xFFE2001A)
private val High = Color(0xFFF1F1F2)
private val Mid = Color(0xFFD5D7DB)
private val Low = Color(0xFF8E9097)

/** The picture the designs are shown on: small for the cards, large for the editor. */
private class Sample(val small: Bitmap, val large: Bitmap, val info: FrameInfo)

private fun fit(source: Bitmap, side: Int): Bitmap {
    val long = max(source.width, source.height)
    if (long <= side) return source
    val k = side.toFloat() / long
    return Bitmap.createScaledBitmap(source, max(1, (source.width * k).toInt()), max(1, (source.height * k).toInt()), true)
}

private fun latestPhoto(context: Context): Uri? = runCatching {
    val collection = MediaStore.Images.Media.EXTERNAL_CONTENT_URI
    val name = MediaStore.Images.Media.DISPLAY_NAME
    context.contentResolver.query(
        collection, arrayOf(MediaStore.Images.Media._ID),
        "$name LIKE ? AND $name NOT LIKE ? AND ${MediaStore.Images.Media.IS_PENDING} = 0",
        // Not a framed photo (named -FRAME, or _FRAME by the first test builds): a frame is shown on a bare one.
        arrayOf("RAWR_%.jpg", "%FRAME.jpg"),
        "${MediaStore.Images.Media.DATE_ADDED} DESC"
    )?.use { cursor -> if (cursor.moveToFirst()) Uri.withAppendedPath(collection, cursor.getLong(0).toString()) else null }
}.getOrNull()

private fun loadSample(context: Context): Sample {
    val look = runCatching { com.rawr.camera.ui.LookSheetState.label.uppercase() }.getOrDefault("")
    val photo = runCatching {
        val uri = latestPhoto(context) ?: return@runCatching null
        val resolver = context.contentResolver
        val exif = resolver.openInputStream(uri)?.use { ExifInterface(it) } ?: return@runCatching null
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        resolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
        var sampling = 1
        while (max(bounds.outWidth, bounds.outHeight) / (sampling * 2) >= 1100) sampling *= 2
        val decoded = resolver.openInputStream(uri)?.use {
            BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inSampleSize = sampling })
        } ?: return@runCatching null
        val turn = when (exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)) {
            ExifInterface.ORIENTATION_ROTATE_90 -> 90f
            ExifInterface.ORIENTATION_ROTATE_180 -> 180f
            ExifInterface.ORIENTATION_ROTATE_270 -> 270f
            else -> 0f
        }
        val upright = if (turn == 0f) decoded
            else Bitmap.createBitmap(decoded, 0, 0, decoded.width, decoded.height, Matrix().apply { postRotate(turn) }, true)
        upright to FrameInfo.read(exif, look)
    }.getOrNull()
    val picture = photo?.first ?: Bitmap.createBitmap(900, 1200, Bitmap.Config.ARGB_8888).also { blank ->
        // No photo yet: a plain sky-to-ground picture, so the designs still show.
        Canvas(blank).drawRect(0f, 0f, 900f, 1200f, Paint().apply {
            shader = LinearGradient(0f, 0f, 0f, 1200f, intArrayOf(0xFF4F6F8F.toInt(), 0xFFB9C4CC.toInt(), 0xFF6B5A45.toInt()),
                floatArrayOf(0f, 0.6f, 1f), Shader.TileMode.CLAMP)
        })
    }
    val info = photo?.second ?: FrameInfo.Sample.copy(look = look.ifEmpty { FrameInfo.Sample.look })
    return Sample(fit(picture, 340), fit(picture, 1000), info)
}

@Composable
private fun FrameScreen(onExit: () -> Unit) {
    val context = LocalContext.current
    var config by remember { mutableStateOf(FrameStore.load(context)) }
    var editing by remember { mutableStateOf(false) }
    var sample by remember { mutableStateOf<Sample?>(null) }
    var logoRevision by remember { mutableIntStateOf(0) }
    val logos = remember(logoRevision) { FrameStore.logos(context) }
    val change: (FrameConfig) -> Unit = { next ->
        config = next
        FrameStore.save(context, next)
    }
    LaunchedEffect(Unit) { sample = withContext(Dispatchers.IO) { loadSample(context) } }
    BackHandler { if (editing) editing = false else onExit() }
    Column(Modifier.fillMaxSize().background(Ground).systemBarsPadding()) {
        Row(Modifier.fillMaxWidth().padding(horizontal = 8.dp, vertical = 6.dp), verticalAlignment = Alignment.CenterVertically) {
            Text("\u2190", color = Mid, fontSize = 22.sp,
                modifier = Modifier.clip(CircleShape).clickable { if (editing) editing = false else onExit() }.padding(12.dp).testTag("frame_back"))
            Text(tr(if (editing) "Edit frame" else "Frames"), color = High, fontSize = 19.sp, fontWeight = FontWeight.SemiBold)
        }
        if (editing) FrameEditor(config, sample, logos, change) { logoRevision++ }
        else FrameChooser(config, sample, logos, change) { editing = true }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun FrameChooser(config: FrameConfig, sample: Sample?, logos: FrameLogos, change: (FrameConfig) -> Unit, edit: () -> Unit) {
    val context = LocalContext.current
    // A card held down: that design on the last photo, large (Paulo, Dec 17: a card's text is small).
    var zoomed by remember { mutableStateOf<FrameConfig?>(null) }
    BackHandler(zoomed != null) { zoomed = null }
    Box(Modifier.fillMaxSize()) {
    Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(horizontal = 14.dp)) {
        CardRow("Photo frame") { Toggle(config.enabled, "frame_enabled") { change(config.copy(enabled = it)) } }
        val groups = listOf("Text over the photo", "A strip added to the photo", "A margin all round")
        groups.forEachIndexed { group, title ->
            Text(tr(title).uppercase(), color = Low, fontSize = 11.sp, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold,
                letterSpacing = 0.8.sp, modifier = Modifier.padding(top = 18.dp, bottom = 8.dp, start = 4.dp))
            Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                FrameStyle.entries.filter { it.group == group }.forEach { style ->
                    val chosen = config.enabled && config.style == style
                    val image = remember(sample, config, style, logos) {
                        sample?.let { FrameRenderer.preview(it.small, config.copy(style = style), it.info, logos).asImageBitmap() }
                    }
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        // The card takes the framed picture's own shape, upright or lying.
                        val shape = if (image != null) image.width.toFloat() / image.height else 0.75f
                        Box(
                            Modifier.height(if (shape > 1f) 132.dp else 196.dp).width((if (shape > 1f) 132.dp else 196.dp) * shape).clip(RoundedCornerShape(6.dp))
                                .border(2.dp, if (chosen) Red else Color.Transparent, RoundedCornerShape(6.dp))
                                .combinedClickable(
                                    onClick = { if (chosen) edit() else change(config.copy(style = style, enabled = true)) },
                                    onLongClick = { zoomed = config.copy(style = style) }
                                )
                                .padding(4.dp).testTag("frame_style_${style.id}"),
                            contentAlignment = Alignment.Center
                        ) {
                            if (image != null) Image(image, contentDescription = style.label, contentScale = ContentScale.Fit, modifier = Modifier.fillMaxSize())
                            if (chosen) Box(Modifier.size(38.dp).clip(CircleShape).background(Color(0x99000000)), contentAlignment = Alignment.Center) {
                                Text("\u270E", color = Color.White, fontSize = 18.sp)
                            }
                        }
                        Text(style.label, color = if (chosen) High else Low, fontSize = 10.sp, fontFamily = FontFamily.Monospace,
                            fontWeight = FontWeight.Bold, letterSpacing = 0.6.sp, modifier = Modifier.padding(top = 6.dp))
                    }
                }
            }
        }
        var presetRevision by remember { mutableIntStateOf(0) }
        val presets = remember(presetRevision) { FrameStore.presets(context) }
        if (presets.isNotEmpty()) {
            Text(tr("My frames").uppercase(), color = Low, fontSize = 11.sp, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold,
                letterSpacing = 0.8.sp, modifier = Modifier.padding(top = 18.dp, bottom = 8.dp, start = 4.dp))
            Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                presets.forEach { preset ->
                    val chosen = config.enabled && config == preset
                    val image = remember(sample, preset, logos) {
                        sample?.let { FrameRenderer.preview(it.small, preset, it.info, logos).asImageBitmap() }
                    }
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        val shape = if (image != null) image.width.toFloat() / image.height else 0.75f
                        Box(
                            Modifier.height(if (shape > 1f) 132.dp else 196.dp).width((if (shape > 1f) 132.dp else 196.dp) * shape).clip(RoundedCornerShape(6.dp))
                                .border(2.dp, if (chosen) Red else Color.Transparent, RoundedCornerShape(6.dp))
                                .combinedClickable(
                                    onClick = { if (chosen) edit() else change(preset) },
                                    onLongClick = { zoomed = preset }
                                ).padding(4.dp),
                            contentAlignment = Alignment.Center
                        ) {
                            if (image != null) Image(image, contentDescription = preset.style.label, contentScale = ContentScale.Fit, modifier = Modifier.fillMaxSize())
                        }
                        Chip("Delete") {
                            FrameStore.deletePreset(context, preset)
                            presetRevision++
                        }
                    }
                }
            }
        }
        Note("Tap a frame to use it, tap it again to choose what it shows.")
        Note("Hold a frame to see it large.")
        Note("Frames are drawn on JPEGs of up to 50 MP: photos, merged HDR brackets, panoramas and what the Renderer develops. DNGs are never changed.")
        Spacer(Modifier.height(24.dp))
    }
    val shown = zoomed
    if (shown != null && sample != null) {
        val large = remember(shown, sample, logos) { FrameRenderer.preview(sample.large, shown, sample.info, logos).asImageBitmap() }
        Box(
            Modifier.fillMaxSize().background(Ground).clickable { zoomed = null }.padding(12.dp).testTag("frame_zoom"),
            contentAlignment = Alignment.Center
        ) {
            Image(large, contentDescription = shown.style.label, contentScale = ContentScale.Fit, modifier = Modifier.fillMaxSize())
        }
    }
    }
}

@Composable
private fun FrameEditor(config: FrameConfig, sample: Sample?, logos: FrameLogos, change: (FrameConfig) -> Unit, logoChanged: () -> Unit) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val image = remember(sample, config, logos) {
        sample?.let { FrameRenderer.preview(it.large, config, it.info, logos).asImageBitmap() }
    }
    val pickLogo = rememberLauncherForActivityResult(ActivityResultContracts.GetContent()) { uri ->
        if (uri != null) scope.launch {
            val saved = withContext(Dispatchers.IO) {
                runCatching {
                    val picked = context.contentResolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it) } ?: return@runCatching false
                    FrameStore.logoFile(context).outputStream().use { fit(picked, 600).compress(Bitmap.CompressFormat.PNG, 100, it) }
                }.getOrDefault(false)
            }
            if (saved) {
                logoChanged()
                change(config.copy(logo = 2))
            }
        }
    }
    val over = config.style == FrameStyle.Overlay
    val info = sample?.info ?: FrameInfo.Sample
    Column(Modifier.fillMaxSize()) {
        Box(Modifier.fillMaxWidth().height(300.dp).padding(horizontal = 14.dp), contentAlignment = Alignment.Center) {
            if (image != null) Image(image, contentDescription = tr("Edit frame"), contentScale = ContentScale.Fit, modifier = Modifier.fillMaxSize())
        }
        Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(horizontal = 14.dp)) {
            Spacer(Modifier.height(10.dp))
            if (over) {
                CardRow("Position") { Segments(listOf("Top", "Middle", "Bottom"), config.position) { change(config.copy(position = it)) } }
                CardRow("Align") { Segments(listOf("Left", "Centre", "Right"), config.align) { change(config.copy(align = it)) } }
            }
            if (config.style != FrameStyle.BorderPlain) {
                CardRow("Size") { Segments(listOf("S", "M", "L"), config.size, translate = false) { change(config.copy(size = it)) } }
            }
            if (over || config.style == FrameStyle.Stamp) CardRow("Colour") {
                Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    FrameRenderer.Colours.forEachIndexed { index, colour ->
                        Box(Modifier.size(26.dp).clip(CircleShape).background(Color(colour))
                            .border(if (config.colour == index) 3.dp else 1.dp, if (config.colour == index) Mid else Line, CircleShape)
                            .clickable { change(config.copy(colour = index)) })
                    }
                }
            }
            Spacer(Modifier.height(8.dp))
            CardRow("Model", config.modelLine) { Toggle(config.showModel, "frame_model") { change(config.copy(showModel = it)) } }
            CardRow("Lens parameters", info.lens) { Toggle(config.showLens, "frame_lens") { change(config.copy(showLens = it)) } }
            CardRow("Date and time", info.date) { Toggle(config.showDate, "frame_date") { change(config.copy(showDate = it)) } }
            CardRow("Look", info.look) { Toggle(config.showLook, "frame_look") { change(config.copy(showLook = it)) } }
            CardRow("Coordinates", info.place) { Toggle(config.showPlace, "frame_place") { change(config.copy(showPlace = it)) } }
            CardRow("Your text") { Toggle(config.showText, "frame_text") { change(config.copy(showText = it)) } }
            Spacer(Modifier.height(8.dp))
            Column(Modifier.fillMaxWidth().padding(vertical = 4.dp).clip(RoundedCornerShape(14.dp)).background(Card).padding(14.dp)) {
                Text(tr("Model line"), color = Mid, fontSize = 15.sp, fontWeight = FontWeight.Medium)
                Text(tr("The first line. It starts as the phone's name; write what you like."), color = Low, fontSize = 12.sp, modifier = Modifier.padding(top = 2.dp))
                Entry(config.modelLine, "frame_model_line") { change(config.copy(modelLine = it)) }
                Chip("Phone's name") { change(config.copy(modelLine = FrameStore.defaultModelLine())) }
            }
            Column(Modifier.fillMaxWidth().padding(vertical = 4.dp).clip(RoundedCornerShape(14.dp)).background(Card).padding(14.dp)) {
                Text(tr("Your text"), color = Mid, fontSize = 15.sp, fontWeight = FontWeight.Medium)
                Entry(config.userText, "frame_user_text") { change(config.copy(userText = it, showText = it.isNotBlank() || config.showText)) }
                Row(Modifier.fillMaxWidth().padding(top = 10.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.SpaceBetween) {
                    Text(tr("Where"), color = Mid, fontSize = 14.sp)
                    // Picking where the text goes shows it (Paulo, Dec 18: with the Your text switch off, Above did nothing).
                    Segments(listOf("Above", "Below", "Replaces model"), config.textWhere) {
                        change(config.copy(textWhere = it, showText = config.userText.isNotBlank() || config.showText))
                    }
                }
                Row(Modifier.fillMaxWidth().padding(top = 10.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.SpaceBetween) {
                    Text(tr("Insert"), color = Mid, fontSize = 14.sp)
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        listOf("{date}", "{lens}", "{look}").forEach { token ->
                            Chip(token, translate = false) { change(config.copy(userText = (config.userText + " " + token).trim(), showText = true)) }
                        }
                    }
                }
            }
            Column(Modifier.fillMaxWidth().padding(vertical = 4.dp).clip(RoundedCornerShape(14.dp)).background(Card).padding(14.dp)) {
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.SpaceBetween) {
                    Text(tr("Logo"), color = Mid, fontSize = 15.sp, fontWeight = FontWeight.Medium)
                    // "Mine" with no image picked yet opens the picker.
                    Segments(listOf("Off", "Rawr", "Mine"), config.logo) { if (it == 2 && logos.own == null) pickLogo.launch("image/*") else change(config.copy(logo = it)) }
                }
                Text(tr("Rawr's mark in the text's colour, or an image of yours. A PNG with a clear background works best."), color = Low, fontSize = 12.sp, modifier = Modifier.padding(top = 2.dp))
                Row(Modifier.padding(top = 4.dp), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Chip("Pick an image") { pickLogo.launch("image/*") }
                    if (logos.own != null) Chip("Remove") {
                        FrameStore.logoFile(context).delete()
                        logoChanged()
                        change(config.copy(logo = if (config.logo == 2) 0 else config.logo))
                    }
                }
            }
            CardRow("Keep the original too") { Toggle(config.keepOriginal, "frame_keep") { change(config.copy(keepOriginal = it)) } }
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically) {
                Chip("Save as my frame") {
                    FrameStore.savePreset(context, config)
                    android.widget.Toast.makeText(context, tr("Saved to My frames"), android.widget.Toast.LENGTH_SHORT).show()
                }
            }
            Note(if (config.keepOriginal) "The framed photo is saved next to the original, with -FRAME in its name."
                else "The photo itself gets the frame; there is no copy without it.")
            Spacer(Modifier.height(28.dp))
        }
    }
}

@Composable
private fun CardRow(title: String, value: String = "", trailing: @Composable () -> Unit) {
    Row(
        Modifier.fillMaxWidth().padding(vertical = 4.dp).clip(RoundedCornerShape(14.dp)).background(Card).padding(horizontal = 14.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Text(tr(title), color = Mid, fontSize = 15.sp, fontWeight = FontWeight.Medium)
        Text(value, color = Low, fontSize = 11.sp, fontFamily = FontFamily.Monospace, maxLines = 1,
            modifier = Modifier.weight(1f).padding(horizontal = 10.dp), textAlign = androidx.compose.ui.text.style.TextAlign.End)
        trailing()
    }
}

@Composable
private fun Toggle(on: Boolean, tag: String, change: (Boolean) -> Unit) {
    Box(
        Modifier.size(46.dp, 24.dp).clip(RoundedCornerShape(12.dp)).background(if (on) Red else Line).clickable { change(!on) }.testTag(tag),
        contentAlignment = if (on) Alignment.CenterEnd else Alignment.CenterStart
    ) {
        Box(Modifier.padding(horizontal = 3.dp).size(18.dp).clip(CircleShape).background(Color(0xFFF4F4F5)))
    }
}

@Composable
private fun Segments(labels: List<String>, selected: Int, translate: Boolean = true, pick: (Int) -> Unit) {
    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        labels.forEachIndexed { index, label ->
            val on = index == selected
            Text(
                (if (translate) tr(label) else label).uppercase(), color = if (on) Red else Low, fontSize = 11.sp,
                fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, maxLines = 1,
                modifier = Modifier.clip(RoundedCornerShape(9.dp)).background(if (on) Color(0xFF241A1B) else Color(0xFF1F2023))
                    .border(1.dp, if (on) Red else Line, RoundedCornerShape(9.dp)).clickable { pick(index) }
                    .padding(horizontal = 12.dp, vertical = 9.dp)
            )
        }
    }
}

@Composable
private fun Chip(label: String, translate: Boolean = true, tap: () -> Unit) {
    Text(
        if (translate) tr(label) else label, color = Mid, fontSize = 12.sp, fontFamily = FontFamily.Monospace,
        modifier = Modifier.padding(top = 8.dp).clip(RoundedCornerShape(9.dp)).background(Color(0xFF1F2023))
            .border(1.dp, Line, RoundedCornerShape(9.dp)).clickable { tap() }.padding(horizontal = 12.dp, vertical = 8.dp)
    )
}

@Composable
private fun Entry(value: String, tag: String, change: (String) -> Unit) {
    BasicTextField(
        value = value,
        onValueChange = { change(it.take(60)) },
        singleLine = true,
        textStyle = TextStyle(color = High, fontSize = 15.sp, fontFamily = FontFamily.Monospace),
        cursorBrush = SolidColor(Red),
        modifier = Modifier.fillMaxWidth().padding(top = 8.dp).clip(RoundedCornerShape(10.dp)).background(Field)
            .border(1.dp, Line, RoundedCornerShape(10.dp)).padding(horizontal = 12.dp, vertical = 12.dp).testTag(tag)
    )
}

@Composable
private fun Note(text: String) {
    Text(tr(text), color = Low, fontSize = 12.sp, modifier = Modifier.padding(top = 12.dp, start = 4.dp, end = 4.dp))
}
