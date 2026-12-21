package com.rawr.camera.frame

import android.content.ContentValues
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorSpace
import android.graphics.Gainmap
import android.graphics.LinearGradient
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.media.ExifInterface
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.provider.DocumentsContract
import android.provider.MediaStore
import android.util.Log
import com.rawr.camera.integration.DeviceNames
import java.io.File
import java.util.concurrent.Executors
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt

// Rawr 17U fork: photo frames (BER Nard asked on Telegram, Dec 17; Paulo's brief: pick what the frame shows and add
// one's own text, as the phone's own camera does). A frame is drawn on the finished JPEG after it is published, so
// every look, film and lens gets it the same way. No brand marks ship with the app: the first line starts as the
// phone's name and is the user's to rewrite, and the logo is Rawr's own mark (Ed's launcher glyph, already in the
// app) or an image the user picks.

/** The frame designs. [group]: 0 text over the photo, 1 a strip added to the photo, 2 a margin all round. */
enum class FrameStyle(val id: String, val label: String, val group: Int) {
    Overlay("overlay", "OVERLAY", 0),
    Stamp("stamp", "STAMP", 0),
    Bar("bar", "BAR", 1),
    BarDark("bar_dark", "BAR DARK", 1),
    Cinema("cinema", "CINEMA", 1),
    Film("film", "FILM EDGE", 1),
    Border("border", "BORDER", 2),
    BorderPlain("border_plain", "PLAIN", 2),
    Instant("instant", "INSTANT", 2);

    companion object {
        fun fromId(id: String?): FrameStyle = entries.firstOrNull { it.id == id } ?: Overlay
    }
}

/** What the user chose. [position] 0 top, 1 middle, 2 bottom; [align] 0 left, 1 centre, 2 right; [size] 0..2. */
data class FrameConfig(
    val enabled: Boolean = false,
    val style: FrameStyle = FrameStyle.Overlay,
    val position: Int = 2,
    val align: Int = 1,
    val size: Int = 0,
    val colour: Int = 0,
    val showModel: Boolean = true,
    val showLens: Boolean = true,
    val showDate: Boolean = false,
    val showLook: Boolean = false,
    val showPlace: Boolean = false,
    val showText: Boolean = false,
    val modelLine: String = "",
    val userText: String = "",
    /** Where the user's text goes: 0 above the model line, 1 below everything, 2 in place of the model line. */
    val textWhere: Int = 1,
    /** 0 none, 1 Rawr's mark (the default), 2 the user's own image. */
    val logo: Int = 1,
    val keepOriginal: Boolean = true
)

/** What a photo says about itself, read from its EXIF. */
data class FrameInfo(
    val focal: String = "",
    val aperture: String = "",
    val shutter: String = "",
    val iso: String = "",
    val date: String = "",
    val shortDate: String = "",
    val look: String = "",
    /** Where the photo was taken, as coordinates; empty when the photo carries none. */
    val place: String = ""
) {
    val lens: String get() = listOf(focal, aperture, shutter, iso).filter { it.isNotEmpty() }.joinToString("  ")

    companion object {
        val Sample = FrameInfo("23mm", "f/1.67", "1/100s", "ISO250", "2026.12.17 15:38", "'26 12 17", "RAWR NTRL", "38.7223\u00B0 N  9.1393\u00B0 W")

        fun read(exif: ExifInterface, look: String): FrameInfo {
            val focal35 = exif.getAttributeInt(ExifInterface.TAG_FOCAL_LENGTH_IN_35MM_FILM, 0)
            val f = exif.getAttributeDouble(ExifInterface.TAG_F_NUMBER, 0.0)
            val t = exif.getAttributeDouble(ExifInterface.TAG_EXPOSURE_TIME, 0.0)
            val iso = exif.getAttributeInt("PhotographicSensitivity", 0).takeIf { it > 0 } ?: exif.getAttributeInt("ISOSpeedRatings", 0)
            val raw = exif.getAttribute(ExifInterface.TAG_DATETIME_ORIGINAL) ?: exif.getAttribute(ExifInterface.TAG_DATETIME).orEmpty()
            // EXIF dates are "yyyy:MM:dd HH:mm:ss".
            val date = if (raw.length >= 16) raw.substring(0, 10).replace(':', '.') + " " + raw.substring(11, 16) else ""
            val short = if (raw.length >= 10) "'" + raw.substring(2, 4) + " " + raw.substring(5, 7) + " " + raw.substring(8, 10) else ""
            val shutter = when {
                t <= 0.0 -> ""
                t >= 0.4 -> (if (t >= 10.0) t.roundToInt().toString() else trim(t, 1)) + "s"
                else -> "1/" + (1.0 / t).roundToInt() + "s"
            }
            return FrameInfo(
                // Values no lens has are left out (the editor once showed "5888mm f/3.73" from its sample photo).
                focal = if (focal35 in 5..3000) "${focal35}mm" else "",
                aperture = if (f >= 0.5 && f <= 64.0) "f/" + trim(f, 2) else "",
                shutter = shutter,
                iso = if (iso > 0) "ISO$iso" else "",
                date = date,
                shortDate = short,
                look = look,
                place = place(exif)
            )
        }

        /** Degrees from EXIF's "deg/1,min/1,sec/100" form; null when it is not that. */
        private fun degrees(value: String?): Double? {
            val parts = value?.split(',') ?: return null
            if (parts.size != 3) return null
            var total = 0.0
            var unit = 1.0
            for (part in parts) {
                val ratio = part.trim().split('/')
                val top = ratio.getOrNull(0)?.toDoubleOrNull() ?: return null
                val bottom = if (ratio.size > 1) ratio[1].toDoubleOrNull() ?: return null else 1.0
                if (bottom == 0.0) return null
                total += top / bottom / unit
                unit *= 60.0
            }
            return total
        }

        private fun place(exif: ExifInterface): String {
            val latitude = degrees(exif.getAttribute(ExifInterface.TAG_GPS_LATITUDE)) ?: return ""
            val longitude = degrees(exif.getAttribute(ExifInterface.TAG_GPS_LONGITUDE)) ?: return ""
            if (latitude == 0.0 && longitude == 0.0) return ""
            val south = exif.getAttribute(ExifInterface.TAG_GPS_LATITUDE_REF).orEmpty().startsWith("S", true)
            val west = exif.getAttribute(ExifInterface.TAG_GPS_LONGITUDE_REF).orEmpty().startsWith("W", true)
            fun part(value: Double, mark: String) = String.format(java.util.Locale.US, "%.4f\u00B0 %s", value, mark)
            return part(latitude, if (south) "S" else "N") + "  " + part(longitude, if (west) "W" else "E")
        }

        private fun trim(value: Double, decimals: Int): String =
            String.format(java.util.Locale.US, "%.${decimals}f", value).trimEnd('0').trimEnd('.')
    }
}

object FrameStore {
    private const val PREFS = "photo_frame"
    val revision = androidx.compose.runtime.mutableIntStateOf(0)

    fun load(context: Context): FrameConfig {
        val p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val d = FrameConfig()
        return FrameConfig(
            enabled = p.getBoolean("enabled", d.enabled),
            style = FrameStyle.fromId(p.getString("style", null)),
            position = p.getInt("position", d.position).coerceIn(0, 2),
            align = p.getInt("align", d.align).coerceIn(0, 2),
            size = p.getInt("size", d.size).coerceIn(0, 2),
            colour = p.getInt("colour", d.colour).coerceIn(0, FrameRenderer.Colours.size - 1),
            showModel = p.getBoolean("show_model", d.showModel),
            showLens = p.getBoolean("show_lens", d.showLens),
            showDate = p.getBoolean("show_date", d.showDate),
            showLook = p.getBoolean("show_look", d.showLook),
            showPlace = p.getBoolean("show_place", d.showPlace),
            showText = p.getBoolean("show_text", d.showText),
            modelLine = p.getString("model_line", null) ?: defaultModelLine(),
            userText = p.getString("user_text", "").orEmpty(),
            textWhere = p.getInt("text_where", d.textWhere).coerceIn(0, 2),
            logo = p.getInt("logo_kind", d.logo).coerceIn(0, 2),
            keepOriginal = p.getBoolean("keep_original", d.keepOriginal)
        )
    }

    fun save(context: Context, c: FrameConfig) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean("enabled", c.enabled).putString("style", c.style.id)
            .putInt("position", c.position).putInt("align", c.align).putInt("size", c.size).putInt("colour", c.colour)
            .putBoolean("show_model", c.showModel).putBoolean("show_lens", c.showLens)
            .putBoolean("show_date", c.showDate).putBoolean("show_look", c.showLook).putBoolean("show_place", c.showPlace)
            .putBoolean("show_text", c.showText)
            .putString("model_line", c.modelLine).putString("user_text", c.userText).putInt("text_where", c.textWhere)
            .putInt("logo_kind", c.logo).putBoolean("keep_original", c.keepOriginal)
            .apply()
        revision.intValue = revision.intValue + 1
    }

    private fun toJson(c: FrameConfig) = org.json.JSONObject()
        .put("style", c.style.id).put("position", c.position).put("align", c.align).put("size", c.size).put("colour", c.colour)
        .put("show_model", c.showModel).put("show_lens", c.showLens).put("show_date", c.showDate).put("show_look", c.showLook)
        .put("show_place", c.showPlace).put("show_text", c.showText).put("model_line", c.modelLine).put("user_text", c.userText)
        .put("text_where", c.textWhere).put("logo_kind", c.logo).put("keep_original", c.keepOriginal)

    private fun fromJson(o: org.json.JSONObject): FrameConfig {
        val d = FrameConfig()
        return FrameConfig(
            enabled = true,
            style = FrameStyle.fromId(o.optString("style")),
            position = o.optInt("position", d.position).coerceIn(0, 2),
            align = o.optInt("align", d.align).coerceIn(0, 2),
            size = o.optInt("size", d.size).coerceIn(0, 2),
            colour = o.optInt("colour", d.colour).coerceIn(0, FrameRenderer.Colours.size - 1),
            showModel = o.optBoolean("show_model", d.showModel),
            showLens = o.optBoolean("show_lens", d.showLens),
            showDate = o.optBoolean("show_date", d.showDate),
            showLook = o.optBoolean("show_look", d.showLook),
            showPlace = o.optBoolean("show_place", d.showPlace),
            showText = o.optBoolean("show_text", d.showText),
            modelLine = o.optString("model_line"),
            userText = o.optString("user_text"),
            textWhere = o.optInt("text_where", d.textWhere).coerceIn(0, 2),
            logo = o.optInt("logo_kind", d.logo).coerceIn(0, 2),
            keepOriginal = o.optBoolean("keep_original", d.keepOriginal)
        )
    }

    const val MAX_PRESETS = 8

    /** "My frames": designs saved as they were set up, newest last. */
    fun presets(context: Context): List<FrameConfig> = runCatching {
        val array = org.json.JSONArray(context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString("presets", "[]"))
        (0 until array.length()).map { fromJson(array.getJSONObject(it)) }
    }.getOrDefault(emptyList())

    private fun writePresets(context: Context, list: List<FrameConfig>) {
        val array = org.json.JSONArray()
        list.forEach { array.put(toJson(it)) }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString("presets", array.toString()).apply()
    }

    /** Saves [c] as one of "My frames" (the oldest goes when there are [MAX_PRESETS]); a design already saved stays once. */
    fun savePreset(context: Context, c: FrameConfig) {
        val saved = c.copy(enabled = true)
        writePresets(context, (presets(context).filter { it != saved } + saved).takeLast(MAX_PRESETS))
    }

    fun deletePreset(context: Context, c: FrameConfig) = writePresets(context, presets(context).filter { it != c.copy(enabled = true) })

    /** The phone's own name as the system gives it (its market name where there is one). */
    fun defaultModelLine(): String = runCatching { DeviceNames.marketingModel() }.getOrDefault(Build.MODEL.orEmpty())

    fun logoFile(context: Context): File = File(context.filesDir, "frame_logo.png")

    fun loadLogo(context: Context): Bitmap? =
        logoFile(context).takeIf { it.exists() }?.let { runCatching { BitmapFactory.decodeFile(it.path) }.getOrNull() }

    @Volatile private var rawrMark: Bitmap? = null

    /**
     * Rawr's mark as a white shape, to be drawn in the frame's text colour: Ed's launcher glyph
     * (ic_launcher_monochrome), cut to the glyph itself (the icon keeps a wide empty margin round it).
     */
    fun rawrLogo(context: Context): Bitmap? = rawrMark ?: runCatching {
        val icon = androidx.core.content.ContextCompat.getDrawable(context, com.rawr.camera.R.drawable.ic_launcher_monochrome) ?: return@runCatching null
        val side = 1024
        val full = Bitmap.createBitmap(side, side, Bitmap.Config.ARGB_8888)
        icon.setBounds(0, 0, side, side)
        icon.draw(Canvas(full))
        Bitmap.createBitmap(full, (side * 0.285f).toInt(), (side * 0.258f).toInt(), (side * 0.44f).toInt(), (side * 0.486f).toInt())
            .also { rawrMark = it }
    }.getOrNull()

    fun logos(context: Context): FrameLogos = FrameLogos(rawrLogo(context), loadLogo(context))
}

/** The two logos a frame can carry. */
class FrameLogos(val rawr: Bitmap?, val own: Bitmap?)

/** Draws a frame. Everything is sized from the photo's short side, so a frame looks the same at any resolution. */
object FrameRenderer {
    /** Text colours of the over-the-photo designs. */
    val Colours = intArrayOf(Color.WHITE, 0xFF111111.toInt(), 0xFFFF8A1F.toInt(), 0xFFE2001A.toInt())

    private val sans: Typeface = Typeface.create(Typeface.DEFAULT, 700, false)
    private val sansPlain: Typeface = Typeface.create(Typeface.DEFAULT, 400, false)
    private val sansLight: Typeface = Typeface.create("sans-serif-light", Typeface.NORMAL)
    private val mono: Typeface = Typeface.MONOSPACE
    private val monoBold: Typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)

    private class Line(val text: String, val kind: Int)  // kind 0 title, 1 data, 2 small

    /** Where the photo sits inside the framed picture. */
    class Layout(val width: Int, val height: Int, val left: Int, val top: Int)

    // S is the size of the phone camera's own small watermark (Paulo, Dec 17: the first S was about twice that).
    private fun scale(c: FrameConfig) = when (c.size) { 0 -> 0.6f; 1 -> 1.0f; else -> 1.5f }

    fun layout(w: Int, h: Int, c: FrameConfig, info: FrameInfo): Layout {
        val base = min(w, h).toFloat()
        val s = scale(c)
        fun px(v: Float) = (base * v).roundToInt()
        return when (c.style) {
            FrameStyle.Overlay, FrameStyle.Stamp -> Layout(w, h, 0, 0)
            FrameStyle.Bar, FrameStyle.BarDark -> {
                // The strip is as tall as what it holds, and never thinner than its plain form.
                val content = max(blockHeight(barLeft(c, info), c.logo != 0, base, s * 0.9f), blockHeight(barRight(c, info), false, base, s * 0.9f))
                Layout(w, h + max(px(0.115f * s), (content + base * 0.05f * s).roundToInt()), 0, 0)
            }
            FrameStyle.Cinema -> px(0.07f * s).let { b -> Layout(w, h + 2 * b, 0, b) }
            FrameStyle.Film -> px(0.03f).let { m -> px(0.075f * s).let { b -> Layout(w + 2 * m, h + 2 * b, m, b) } }
            FrameStyle.Border -> px(0.05f).let { m ->
                val content = blockHeight(stack(c, info), c.logo != 0, base, s * 0.9f)
                Layout(w + 2 * m, h + m + max(px(0.125f * s), (content + base * 0.06f * s).roundToInt()), m, m)
            }
            FrameStyle.BorderPlain -> px(0.055f).let { m -> Layout(w + 2 * m, h + 2 * m, m, m) }
            FrameStyle.Instant -> px(0.055f).let { m -> Layout(w + 2 * m, h + m + px(0.20f * s), m, m) }
        }
    }

    private fun userLine(c: FrameConfig, info: FrameInfo): String =
        c.userText.replace("{date}", info.date).replace("{lens}", info.lens).replace("{look}", info.look)
            .replace("{model}", c.modelLine).trim()

    private fun title(c: FrameConfig, info: FrameInfo): String {
        val user = if (c.showText) userLine(c, info) else ""
        return when {
            user.isNotEmpty() && c.textWhere == 2 -> user
            c.showModel -> c.modelLine.trim()
            else -> ""
        }
    }

    /** Date, look and place, those that are switched on and known, as one line's parts. */
    private fun extras(c: FrameConfig, info: FrameInfo): List<String> = listOfNotNull(
        info.date.takeIf { c.showDate && it.isNotEmpty() },
        info.look.takeIf { c.showLook && it.isNotEmpty() },
        info.place.takeIf { c.showPlace && it.isNotEmpty() }
    )

    /** Date and look share a line; the place has its own (all three on one ran off a photo held upright). */
    private fun extraLines(c: FrameConfig, info: FrameInfo): List<String> {
        val all = extras(c, info)
        val place = info.place.takeIf { c.showPlace && it.isNotEmpty() }
        val first = all.filter { it != place }.joinToString("   ")
        return listOfNotNull(first.takeIf { it.isNotEmpty() }, place)
    }

    /** The lines of the centred designs, top to bottom. */
    private fun stack(c: FrameConfig, info: FrameInfo): List<Line> {
        val user = if (c.showText) userLine(c, info) else ""
        val out = ArrayList<Line>()
        if (user.isNotEmpty() && c.textWhere == 0) out += Line(user, 2)
        title(c, info).takeIf { it.isNotEmpty() }?.let { out += Line(it, 0) }
        if (c.showLens && info.lens.isNotEmpty()) out += Line(info.lens, 1)
        extraLines(c, info).forEach { out += Line(it, 1) }
        if (user.isNotEmpty() && c.textWhere == 1) out += Line(user, 2)
        return out
    }

    /** The strip designs' left side: the model line with the user's text above or below it. */
    private fun barLeft(c: FrameConfig, info: FrameInfo): List<Line> {
        val user = if (c.showText) userLine(c, info) else ""
        val out = ArrayList<Line>()
        if (user.isNotEmpty() && c.textWhere == 0) out += Line(user, 2)
        title(c, info).takeIf { it.isNotEmpty() }?.let { out += Line(it, 0) }
        if (user.isNotEmpty() && c.textWhere == 1) out += Line(user, 2)
        return out
    }

    /** The strip designs' right side: lens parameters, then date, look and place. */
    private fun barRight(c: FrameConfig, info: FrameInfo): List<Line> {
        val out = ArrayList<Line>()
        if (c.showLens && info.lens.isNotEmpty()) out += Line(info.lens, 1)
        extraLines(c, info).forEach { out += Line(it, 1) }
        return out
    }

    private fun paint(kind: Int, base: Float, s: Float, colour: Int): Paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
        color = colour
        when (kind) {
            0 -> { typeface = sans; textSize = base * 0.030f * s; letterSpacing = 0.06f }
            1 -> { typeface = mono; textSize = base * 0.025f * s; letterSpacing = 0.08f }
            else -> { typeface = sansLight; textSize = base * 0.024f * s; letterSpacing = 0.02f }
        }
    }

    private fun lineWidth(line: Line, heavy: Paint): Float {
        val cut = line.text.indexOf(' ')
        if (line.kind != 0 || cut <= 0) return heavy.measureText(line.text)
        val plain = Paint(heavy).apply { typeface = sansPlain }
        return heavy.measureText(line.text.substring(0, cut + 1)) + plain.measureText(line.text.substring(cut + 1))
    }

    /** Height of [lines] set as a block at scale [s] (the text only). */
    private fun textHeight(lines: List<Line>, base: Float, s: Float): Float {
        if (lines.isEmpty()) return 0f
        val gap = base * 0.012f * s
        return lines.sumOf { (paint(it.kind, base, s, 0).textSize + gap).toDouble() }.toFloat() - gap
    }

    /** Height of a block with its logo: the logo is as tall as the text, and never smaller than a readable mark. */
    private fun blockHeight(lines: List<Line>, logo: Boolean, base: Float, s: Float): Float =
        max(textHeight(lines, base, s), if (logo) base * 0.046f * s else 0f)

    /**
     * Draws [lines] as a block, no wider than [room] (a line that is too long is set smaller). [anchorY] is the
     * block's top (from = 0), middle (1) or bottom (2). A logo stands to the left of the lines, as tall as they are,
     * with a hairline between (Paulo picked this place, Dec 17); the lines then start at the hairline.
     */
    private fun block(
        canvas: Canvas, lines: List<Line>, logo: Bitmap?, tinted: Boolean, base: Float, s: Float, colour: Int, dim: Int,
        x: Float, align: Int, anchorY: Float, from: Int, room: Float
    ) {
        if (lines.isEmpty() && logo == null) return
        val gap = base * 0.012f * s
        val total = blockHeight(lines, logo != null, base, s)
        val logoH = if (logo != null) total else 0f
        val logoW = if (logo != null) logoH * logo.width / max(1, logo.height) else 0f
        val space = if (logo != null && lines.isNotEmpty()) base * 0.014f * s else 0f
        val lead = logoW + 2f * space
        val paints = lines.map { paint(it.kind, base, s, if (it.kind == 0) colour else dim) }
        val widths = lines.mapIndexed { i, line ->
            val wide = lineWidth(line, paints[i])
            val fits = max(1f, room - lead)
            if (wide > fits) {
                paints[i].textSize = paints[i].textSize * fits / wide
                fits
            } else wide
        }
        val textWidth = widths.maxOrNull() ?: 0f
        val top = when (from) { 0 -> anchorY; 1 -> anchorY - total / 2f; else -> anchorY - total }
        val left = when (align) { 0 -> x; 1 -> x - (lead + textWidth) / 2f; else -> x - (lead + textWidth) }
        if (logo != null) {
            canvas.drawBitmap(logo, null, RectF(left, top, left + logoW, top + logoH), Paint(Paint.FILTER_BITMAP_FLAG or Paint.ANTI_ALIAS_FLAG).apply {
                // Rawr's mark takes the text's colour; the user's own image is drawn as it is.
                if (tinted) colorFilter = android.graphics.PorterDuffColorFilter(colour, android.graphics.PorterDuff.Mode.SRC_IN)
            })
            if (lines.isNotEmpty()) {
                val rule = Paint().apply { color = colour; alpha = 140 }
                val thick = max(1f, base * 0.0012f)
                canvas.drawRect(left + logoW + space - thick / 2f, top, left + logoW + space + thick / 2f, top + logoH, rule)
            }
        }
        // With a logo the lines hang from the hairline; without one they follow the block's own alignment.
        val textAlign = if (logo != null) 0 else align
        val textX = if (logo != null) left + lead else x
        var y = top + (total - textHeight(lines, base, s)) / 2f
        lines.forEachIndexed { i, line ->
            val p = paints[i]
            p.textAlign = when (textAlign) { 0 -> Paint.Align.LEFT; 1 -> Paint.Align.CENTER; else -> Paint.Align.RIGHT }
            // Baseline so that the capitals fill the line's box.
            if (line.kind == 0) titleText(canvas, line.text, textX, y + p.textSize * 0.86f, textAlign, p)
            else canvas.drawText(line.text, textX, y + p.textSize * 0.86f, p)
            y += paint(line.kind, base, s, 0).textSize + gap
        }
    }

    /** The model line: its first word heavy, the rest plain, as a maker's mark is usually set. */
    private fun titleText(canvas: Canvas, text: String, x: Float, baseline: Float, align: Int, heavy: Paint) {
        val cut = text.indexOf(' ')
        if (cut <= 0) {
            canvas.drawText(text, x, baseline, heavy)
            return
        }
        val plain = Paint(heavy).apply { typeface = sansPlain }
        val head = text.substring(0, cut + 1)
        val tail = text.substring(cut + 1)
        heavy.textAlign = Paint.Align.LEFT
        plain.textAlign = Paint.Align.LEFT
        val headWidth = heavy.measureText(head)
        val width = headWidth + plain.measureText(tail)
        val left = when (align) { 0 -> x; 1 -> x - width / 2f; else -> x - width }
        canvas.drawText(head, left, baseline, heavy)
        canvas.drawText(tail, left + headWidth, baseline, plain)
    }

    private fun one(canvas: Canvas, text: String, kind: Int, base: Float, s: Float, colour: Int, x: Float, align: Int, midY: Float, face: Typeface? = null) {
        if (text.isEmpty()) return
        val p = paint(kind, base, s, colour)
        if (face != null) p.typeface = face
        p.textAlign = when (align) { 0 -> Paint.Align.LEFT; 1 -> Paint.Align.CENTER; else -> Paint.Align.RIGHT }
        canvas.drawText(text, x, midY + p.textSize * 0.36f, p)
    }

    /**
     * Draws the frame of a photo that sits at [lay]'s place on [canvas] ([w] x [h] photo pixels). The photo itself is
     * drawn by the caller; for the over-the-photo designs this goes on top of it.
     */
    fun draw(canvas: Canvas, w: Int, h: Int, lay: Layout, c: FrameConfig, info: FrameInfo, logos: FrameLogos) {
        val base = min(w, h).toFloat()
        val s = scale(c)
        val logo = when (c.logo) { 1 -> logos.rawr; 2 -> logos.own; else -> null }
        val tinted = c.logo == 1
        val fw = lay.width.toFloat()
        val fh = lay.height.toFloat()
        val pl = lay.left.toFloat()
        val pt = lay.top.toFloat()
        val pb = pt + h
        val fill = Paint()
        fun band(l: Float, t: Float, r: Float, b: Float, colour: Int) { fill.shader = null; fill.color = colour; canvas.drawRect(l, t, r, b, fill) }
        fun surround(colour: Int) {
            band(0f, 0f, fw, pt, colour); band(0f, pb, fw, fh, colour); band(0f, pt, pl, pb, colour); band(pl + w, pt, fw, pb, colour)
        }
        val user = if (c.showText) userLine(c, info) else ""
        when (c.style) {
            FrameStyle.Overlay -> {
                val lines = stack(c, info)
                if (lines.isEmpty() && logo == null) return
                val colour = Colours[c.colour.coerceIn(0, Colours.size - 1)]
                val pad = base * 0.045f
                // A soft shade behind light text, so it reads on a bright picture; none in the middle of the frame.
                if (c.colour != 1 && c.position != 1) {
                    val depth = base * (0.16f + 0.05f * lines.size) * s
                    val top = c.position == 0
                    fill.shader = LinearGradient(0f, if (top) 0f else h - depth, 0f, if (top) depth else h.toFloat(),
                        if (top) 0x8C000000.toInt() else 0, if (top) 0 else 0x8C000000.toInt(), Shader.TileMode.CLAMP)
                    canvas.drawRect(0f, if (top) 0f else h - depth, w.toFloat(), if (top) depth else h.toFloat(), fill)
                }
                val x = when (c.align) { 0 -> pad; 1 -> w / 2f; else -> w - pad }
                val y = when (c.position) { 0 -> pad; 1 -> h / 2f; else -> h - pad }
                block(canvas, lines, logo, tinted, base, s, colour, colour, x, c.align, y, c.position, w - 2f * pad)
            }
            FrameStyle.Stamp -> {
                val text = info.shortDate.ifEmpty { info.date }
                val p = paint(1, base, s * 1.5f, Colours[if (c.colour == 0) 2 else c.colour]).apply { typeface = monoBold; textAlign = Paint.Align.RIGHT }
                canvas.drawText(text, w - base * 0.05f, h - base * 0.05f, p)
            }
            FrameStyle.Bar, FrameStyle.BarDark -> {
                val dark = c.style == FrameStyle.BarDark
                val bg = if (dark) 0xFF0A0A0A.toInt() else Color.WHITE
                val fg = if (dark) 0xFFF2F2F2.toInt() else 0xFF111111.toInt()
                val dim = 0xFF8A8A8A.toInt()
                band(0f, pb, fw, fh, bg)
                val mid = (pb + fh) / 2f
                val pad = base * 0.04f
                val room = fw - 2f * pad
                block(canvas, barLeft(c, info), logo, tinted, base, s * 0.9f, fg, dim, pad, 0, mid, 1, room * 0.56f)
                block(canvas, barRight(c, info), null, false, base, s * 0.9f, fg, dim, fw - pad, 2, mid, 1, room * 0.40f)
            }
            FrameStyle.Cinema -> {
                band(0f, 0f, fw, pt, Color.BLACK); band(0f, pb, fw, fh, Color.BLACK)
                val pad = base * 0.035f
                val hi = 0xFFE8E8E8.toInt()
                val lo = 0xFFB8B8B8.toInt()
                one(canvas, title(c, info), 1, base, s * 0.85f, hi, pad, 0, pt / 2f)
                one(canvas, if (c.showLook) info.look else "", 1, base, s * 0.85f, hi, fw - pad, 2, pt / 2f)
                one(canvas, if (c.showLens) info.lens else "", 1, base, s * 0.85f, lo, pad, 0, (pb + fh) / 2f)
                one(canvas, if (user.isNotEmpty() && c.textWhere != 2) user else if (c.showDate) info.date else "", 1, base, s * 0.85f, lo, fw - pad, 2, (pb + fh) / 2f)
            }
            FrameStyle.Film -> {
                surround(0xFF0B0B0B.toInt())
                val orange = 0xFFF2A33A.toInt()
                one(canvas, title(c, info), 1, base, s * 0.9f, orange, pl, 0, pt / 2f, monoBold)
                one(canvas, if (c.showDate) info.shortDate else "", 1, base, s * 0.9f, orange, fw - pl, 2, pt / 2f, monoBold)
                one(canvas, if (c.showLens) info.lens else "", 1, base, s * 0.85f, orange, pl, 0, (pb + fh) / 2f)
                one(canvas, if (user.isNotEmpty() && c.textWhere != 2) user else if (c.showLook) info.look else "", 1, base, s * 0.85f, orange, fw - pl, 2, (pb + fh) / 2f)
            }
            FrameStyle.Border -> {
                surround(Color.WHITE)
                block(canvas, stack(c, info), logo, tinted, base, s * 0.9f, 0xFF111111.toInt(), 0xFF8A8A8A.toInt(), fw / 2f, 1, (pb + fh) / 2f, 1, fw - 2f * pl)
            }
            FrameStyle.BorderPlain -> surround(Color.WHITE)
            FrameStyle.Instant -> {
                surround(0xFFF7F4EC.toInt())
                val big = if (user.isNotEmpty()) user else title(c, info)
                val mid = (pb + fh) / 2f
                val p = paint(2, base, s * 1.7f, 0xFF2B2B2B.toInt()).apply { textAlign = Paint.Align.CENTER }
                if (big.isNotEmpty()) canvas.drawText(big, fw / 2f, mid, p)
                val small = listOfNotNull(
                    title(c, info).takeIf { user.isNotEmpty() && it != user && it.isNotEmpty() },
                    info.lens.takeIf { c.showLens && it.isNotEmpty() },
                    info.date.takeIf { c.showDate && it.isNotEmpty() }
                ).joinToString("  ·  ")
                one(canvas, small, 1, base, s * 0.75f, 0xFF9A958A.toInt(), fw / 2f, 1, mid + base * 0.045f * s)
            }
        }
    }

    /** A framed copy of [src] (kept as it is), for the previews. */
    fun preview(src: Bitmap, c: FrameConfig, info: FrameInfo, logos: FrameLogos): Bitmap {
        val lay = layout(src.width, src.height, c, info)
        val out = Bitmap.createBitmap(lay.width, lay.height, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(out)
        canvas.drawBitmap(src, lay.left.toFloat(), lay.top.toFloat(), null)
        draw(canvas, src.width, src.height, lay, c, info, logos)
        return out
    }
}

/** Frames a published JPEG in the background: a second file next to it, or in its place. */
object PhotoFrames {
    private const val TAG = "PhotoFrame"
    private const val MAX_PIXELS = 52_000_000L
    private val worker = Executors.newSingleThreadExecutor { r -> Thread(r, "photo-frame").apply { priority = Thread.NORM_PRIORITY - 1 } }
    private val main = Handler(Looper.getMainLooper())

    /** Called when a photo's JPEG is in the gallery. [onFramed] gets the framed file's place, on the main thread. */
    fun onPublished(context: Context, uri: Uri, quality: Int, look: String, merged: Boolean = false, onFramed: (Uri) -> Unit = {}) {
        val config = FrameStore.load(context)
        if (!config.enabled) return
        val app = context.applicationContext
        worker.execute {
            val started = System.nanoTime()
            try {
                // The shots of a bracket set or a panorama are material for the merge: they stay bare, and the merged
                // picture gets the frame ([merged]).
                val name = displayName(app, uri)
                if (!merged && (name.contains("_BKT") || name.contains("_PANO"))) return@execute
                if (name.contains("-FRAME.")) return@execute
                val out = frame(app, uri, config, quality.coerceIn(90, 100), look)
                Log.i(TAG, "FRAME style=${config.style.id} keep=${config.keepOriginal} ms=${(System.nanoTime() - started) / 1_000_000} out=$out")
                if (out != null) main.post { onFramed(out) }
            } catch (t: Throwable) {
                // The photo itself is never at risk: on any failure it stays as it was taken.
                Log.w(TAG, "FRAME failed for $uri", t)
            }
        }
    }

    private fun frame(context: Context, uri: Uri, config: FrameConfig, quality: Int, look: String): Uri? {
        val resolver = context.contentResolver
        val sourceExif = resolver.openInputStream(uri)?.use { ExifInterface(it) } ?: return null
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        resolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
        if (bounds.outWidth <= 0 || bounds.outWidth.toLong() * bounds.outHeight > MAX_PIXELS) {
            Log.i(TAG, "FRAME skipped: ${bounds.outWidth}x${bounds.outHeight} is over the size a frame is drawn on")
            return null
        }
        val source = resolver.openInputStream(uri)?.use {
            BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 })
        } ?: return null
        val turn = when (sourceExif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)) {
            ExifInterface.ORIENTATION_ROTATE_90 -> 90
            ExifInterface.ORIENTATION_ROTATE_180 -> 180
            ExifInterface.ORIENTATION_ROTATE_270 -> 270
            else -> 0
        }
        // The photo upright, as it is seen: the frame is drawn the way the picture is looked at.
        val w = if (turn % 180 == 0) source.width else source.height
        val h = if (turn % 180 == 0) source.height else source.width
        val info = FrameInfo.read(sourceExif, look)
        val lay = FrameRenderer.layout(w, h, config, info)
        val place = Matrix().apply {
            postRotate(turn.toFloat())
            // A turn about the corner leaves the picture outside the frame: bring it back by its upright width or height.
            when (turn) { 90 -> postTranslate(w.toFloat(), 0f); 180 -> postTranslate(w.toFloat(), h.toFloat()); 270 -> postTranslate(0f, h.toFloat()) }
            postTranslate(lay.left.toFloat(), lay.top.toFloat())
        }
        val space = source.colorSpace ?: ColorSpace.get(ColorSpace.Named.SRGB)
        val framed = Bitmap.createBitmap(lay.width, lay.height, Bitmap.Config.ARGB_8888, false, space)
        val canvas = Canvas(framed)
        canvas.drawBitmap(source, place, Paint(Paint.FILTER_BITMAP_FLAG))
        FrameRenderer.draw(canvas, w, h, lay, config, info, FrameStore.logos(context))
        if (Build.VERSION.SDK_INT >= 34) carryGainmap(source, framed, place, lay)
        source.recycle()

        val temp = File(context.cacheDir, "frame_${System.nanoTime()}.jpg")
        try {
            temp.outputStream().use { check(framed.compress(Bitmap.CompressFormat.JPEG, quality, it)) { "JPEG encode failed" } }
            framed.recycle()
            // The photo's own EXIF block goes into the framed file whole (every field, the description's lines, the
            // lens name), with only the orientation and the size set to the framed picture's.
            val details = runCatching {
                resolver.openInputStream(uri)?.use { exifBlock(it) }?.also { uprightExif(it, lay.width, lay.height) }
            }.onFailure { Log.w(TAG, "FRAME: the photo's details were not copied", it) }.getOrNull()
            val target = if (config.keepOriginal) sibling(context, uri) else null
            val destination = target ?: uri
            resolver.openOutputStream(destination, "wt")?.use { out ->
                java.io.DataInputStream(temp.inputStream().buffered(1 shl 16)).use { input ->
                    val head = ByteArray(12)
                    input.readFully(head)
                    check(head[0] == 0xFF.toByte() && head[1] == 0xD8.toByte()) { "Not a JPEG" }
                    out.write(head, 0, 2)
                    if (details != null) out.write(details)
                    val ownExif = head[2] == 0xFF.toByte() && head[3] == 0xE1.toByte() && String(head, 6, 4, Charsets.US_ASCII) == "Exif"
                    if (ownExif && details != null) {
                        // The encoder's own (empty) EXIF block gives way to the photo's.
                        val length = ((head[4].toInt() and 0xFF) shl 8) or (head[5].toInt() and 0xFF)
                        check(input.skipBytes(length - 8) == length - 8) { "Short JPEG" }
                    } else {
                        out.write(head, 2, 10)
                    }
                    input.copyTo(out, 1 shl 16)
                }
            } ?: error("Cannot write $destination")
            if (target != null && target.authority == MediaStore.AUTHORITY) {
                resolver.update(target, ContentValues().apply { put(MediaStore.Images.Media.IS_PENDING, 0) }, null, null)
            }
            return destination
        } finally {
            temp.delete()
        }
    }

    /** The EXIF block (APP1) of a JPEG, marker and length included; null when it has none. */
    private fun exifBlock(stream: java.io.InputStream): ByteArray? {
        val input = java.io.DataInputStream(stream.buffered(1 shl 16))
        if (input.readUnsignedShort() != 0xFFD8) return null
        while (true) {
            val marker = input.readUnsignedShort()
            if (marker == 0xFFDA || marker == 0xFFD9 || marker shr 8 != 0xFF) return null
            val length = input.readUnsignedShort()
            if (length < 2) return null
            val body = ByteArray(length - 2)
            input.readFully(body)
            if (marker == 0xFFE1 && body.size > 14 && String(body, 0, 4, Charsets.US_ASCII) == "Exif") {
                return ByteArray(4 + body.size).also {
                    it[0] = 0xFF.toByte(); it[1] = 0xE1.toByte(); it[2] = (length shr 8).toByte(); it[3] = length.toByte()
                    body.copyInto(it, 4)
                }
            }
        }
    }

    /** Sets an EXIF block's orientation to upright and its picture size to [width] x [height], in place. */
    private fun uprightExif(block: ByteArray, width: Int, height: Int) {
        val tiff = 10  // marker, length and "Exif\0\0" come first
        val little = block[tiff] == 'I'.code.toByte()
        fun u16(at: Int): Int {
            val a = block[at].toInt() and 0xFF
            val b = block[at + 1].toInt() and 0xFF
            return if (little) a or (b shl 8) else (a shl 8) or b
        }
        fun u32(at: Int): Int = if (little) u16(at) or (u16(at + 2) shl 16) else (u16(at) shl 16) or u16(at + 2)
        fun put16(at: Int, value: Int) {
            block[if (little) at else at + 1] = value.toByte()
            block[if (little) at + 1 else at] = (value shr 8).toByte()
        }
        fun put32(at: Int, value: Int) {
            if (little) { put16(at, value and 0xFFFF); put16(at + 2, value ushr 16) }
            else { put16(at, value ushr 16); put16(at + 2, value and 0xFFFF) }
        }
        val first = tiff + u32(tiff + 4)
        var sub = 0
        for (i in 0 until u16(first)) {
            val entry = first + 2 + i * 12
            when (u16(entry)) {
                0x0112 -> put16(entry + 8, 1)
                0x8769 -> sub = tiff + u32(entry + 8)
            }
        }
        if (sub > 0) for (i in 0 until u16(sub)) {
            val entry = sub + 2 + i * 12
            val tag = u16(entry)
            if (tag == 0xA002 || tag == 0xA003) {
                val value = if (tag == 0xA002) width else height
                when (u16(entry + 2)) {
                    3 -> put16(entry + 8, min(value, 65535))
                    4 -> put32(entry + 8, value)
                }
            }
        }
    }

    private fun displayName(context: Context, uri: Uri): String = runCatching {
        context.contentResolver.query(uri, arrayOf(MediaStore.MediaColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) it.getString(0) else null
        }
    }.getOrNull().orEmpty()

    /**
     * The file next to [uri] that takes the framed picture, named after it with -FRAME: a new one, or the one already
     * there (a photo developed again in the Renderer). Null when one cannot be made there.
     */
    private fun sibling(context: Context, uri: Uri): Uri? = runCatching {
        val resolver = context.contentResolver
        if (uri.authority == MediaStore.AUTHORITY) {
            val columns = arrayOf(MediaStore.Images.Media.DISPLAY_NAME, MediaStore.Images.Media.RELATIVE_PATH, MediaStore.Images.Media.VOLUME_NAME)
            resolver.query(uri, columns, null, null, null)?.use { cursor ->
                if (!cursor.moveToFirst()) return@use null
                val name = cursor.getString(0).orEmpty()
                val collection = MediaStore.Images.Media.getContentUri(cursor.getString(2) ?: MediaStore.VOLUME_EXTERNAL_PRIMARY)
                resolver.query(
                    collection, arrayOf(MediaStore.Images.Media._ID),
                    "${MediaStore.Images.Media.DISPLAY_NAME} = ? AND ${MediaStore.Images.Media.RELATIVE_PATH} = ?",
                    arrayOf(framedName(name), cursor.getString(1).orEmpty()), null
                )?.use { old -> if (old.moveToFirst()) return@runCatching android.content.ContentUris.withAppendedId(collection, old.getLong(0)) }
                val values = ContentValues().apply {
                    put(MediaStore.Images.Media.DISPLAY_NAME, framedName(name))
                    put(MediaStore.Images.Media.MIME_TYPE, "image/jpeg")
                    put(MediaStore.Images.Media.RELATIVE_PATH, cursor.getString(1))
                    put(MediaStore.Images.Media.IS_PENDING, 1)
                }
                resolver.insert(collection, values)
            }
        } else if (DocumentsContract.isTreeUri(uri)) {
            val name = resolver.query(uri, arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME), null, null, null)?.use {
                if (it.moveToFirst()) it.getString(0) else null
            }.orEmpty()
            val parent = DocumentsContract.buildDocumentUriUsingTree(uri, DocumentsContract.getTreeDocumentId(uri))
            DocumentsContract.createDocument(resolver, parent, "image/jpeg", framedName(name))
        } else null
    }.onFailure { Log.w(TAG, "FRAME: no second file next to $uri, the photo itself gets the frame", it) }.getOrNull()

    private fun framedName(name: String): String {
        val stem = name.substringBeforeLast('.', name).ifEmpty { "RAWR" }
        // A hyphen: PANO and BRACKET look their own shots up as "..._PANO3_..." and must not take the framed picture for one.
        return "${stem}-FRAME.jpg"
    }

    /**
     * Ultra HDR: the framed picture gets the photo's gain map, moved and turned with it, with the frame's own area
     * set to "no gain" so the frame stays as drawn on an HDR screen.
     */
    @androidx.annotation.RequiresApi(34)
    private fun carryGainmap(source: Bitmap, framed: Bitmap, place: Matrix, lay: FrameRenderer.Layout) {
        runCatching {
            val gainmap = source.gainmap ?: return
            val contents = gainmap.gainmapContents
            // The map is smaller than the photo; the framed map keeps that ratio.
            val ratio = contents.width.toFloat() / source.width
            val mw = max(1, (lay.width * ratio).roundToInt())
            val mh = max(1, (lay.height * ratio).roundToInt())
            val alphaOnly = contents.config == Bitmap.Config.ALPHA_8
            val map = Bitmap.createBitmap(mw, mh, if (alphaOnly) Bitmap.Config.ALPHA_8 else Bitmap.Config.ARGB_8888)
            val minRatio = gainmap.ratioMin
            val maxRatio = gainmap.ratioMax
            val gamma = gainmap.gamma
            fun neutral(i: Int): Int {
                val lo = ln(max(minRatio[i], 1e-6f).toDouble())
                val hi = ln(max(maxRatio[i], 1e-6f).toDouble())
                if (hi - lo < 1e-6) return 0
                val t = ((0.0 - lo) / (hi - lo)).coerceIn(0.0, 1.0)
                return (t.pow(gamma[i].toDouble()) * 255.0).roundToInt().coerceIn(0, 255)
            }
            if (alphaOnly) map.eraseColor(Color.argb(neutral(0), 0, 0, 0))
            else map.eraseColor(Color.rgb(neutral(0), neutral(1), neutral(2)))
            val canvas = Canvas(map)
            val move = Matrix().apply {
                // Map pixels to photo pixels, the photo's own placement, then back to map pixels.
                postScale(source.width.toFloat() / contents.width, source.height.toFloat() / contents.height)
                postConcat(place)
                postScale(ratio, ratio)
            }
            canvas.drawBitmap(contents, move, Paint(Paint.FILTER_BITMAP_FLAG).apply {
                xfermode = android.graphics.PorterDuffXfermode(android.graphics.PorterDuff.Mode.SRC)
            })
            val framedMap = Gainmap(map)
            framedMap.setRatioMin(minRatio[0], minRatio[1], minRatio[2])
            framedMap.setRatioMax(maxRatio[0], maxRatio[1], maxRatio[2])
            framedMap.setGamma(gamma[0], gamma[1], gamma[2])
            gainmap.epsilonSdr.let { framedMap.setEpsilonSdr(it[0], it[1], it[2]) }
            gainmap.epsilonHdr.let { framedMap.setEpsilonHdr(it[0], it[1], it[2]) }
            framedMap.displayRatioForFullHdr = gainmap.displayRatioForFullHdr
            framedMap.minDisplayRatioForHdrTransition = gainmap.minDisplayRatioForHdrTransition
            framed.gainmap = framedMap
        }.onFailure { Log.w(TAG, "FRAME: the gain map was not carried over, the framed photo is SDR", it) }
    }
}
