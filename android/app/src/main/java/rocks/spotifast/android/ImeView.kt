package rocks.spotifast.android

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager

/**
 * NativeActivity has no text input of its own: its window is no editor, so the keyboard
 * cannot be shown for it and an IME has no connection to type into. This invisible view is
 * the editor. It shows the keyboard while the Rust UI has a text field focused and hands
 * what the keyboard types to Rust as characters and key codes (egui text events).
 */
class ImeView(context: Context) : View(context) {
    private val imm = context.getSystemService(InputMethodManager::class.java)
    private val handler = Handler(Looper.getMainLooper())
    private var shown = false

    private val poll = object : Runnable {
        override fun run() {
            val want = nativeWantsIme()
            if (want != shown) {
                shown = want
                if (want) {
                    requestFocus()
                    imm.restartInput(this@ImeView)
                    imm.showSoftInput(this@ImeView, 0)
                } else {
                    imm.hideSoftInputFromWindow(windowToken, 0)
                    clearFocus()
                }
            }
            handler.postDelayed(this, 100)
        }
    }

    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (hasWindowFocus()) handler.post(poll)
    }

    // Only a focused window can show the keyboard: stop asking while the app is in the
    // background, where the poll would keep the main thread busy for nothing.
    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        handler.removeCallbacks(poll)
        if (hasWindowFocus) handler.post(poll)
    }

    override fun onDetachedFromWindow() {
        handler.removeCallbacks(poll)
        super.onDetachedFromWindow()
    }

    override fun onCheckIsTextEditor() = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        // Visible-password text keeps keyboards from composing words, so each character
        // arrives committed (egui has no composition to show).
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_FLAG_NO_EXTRACT_UI or
            EditorInfo.IME_ACTION_DONE
        return object : BaseInputConnection(this, false) {
            // What the keyboard is still composing has already been typed into egui, which
            // knows no composition. Each update or the final commit replaces it, not adds to it.
            private var composing = 0

            private fun replaceComposing(text: CharSequence) {
                repeat(composing) { nativeKey(KeyEvent.KEYCODE_DEL) }
                composing = 0
                text.codePoints().forEach { nativeChar(it) }
            }

            override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean {
                replaceComposing(text)
                return true
            }

            override fun setComposingText(text: CharSequence, newCursorPosition: Int): Boolean {
                replaceComposing(text)
                composing = text.codePoints().count().toInt()
                return true
            }

            override fun finishComposingText(): Boolean {
                composing = 0
                return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                composing = 0
                repeat(beforeLength) { nativeKey(KeyEvent.KEYCODE_DEL) }
                repeat(afterLength) { nativeKey(KeyEvent.KEYCODE_FORWARD_DEL) }
                return true
            }

            override fun sendKeyEvent(event: KeyEvent): Boolean {
                if (event.action == KeyEvent.ACTION_DOWN) {
                    if (event.unicodeChar != 0 && event.keyCode != KeyEvent.KEYCODE_ENTER) {
                        nativeChar(event.unicodeChar)
                    } else {
                        nativeKey(event.keyCode)
                    }
                }
                return true
            }

            override fun performEditorAction(editorAction: Int): Boolean {
                nativeKey(KeyEvent.KEYCODE_ENTER)
                return true
            }
        }
    }

    private external fun nativeWantsIme(): Boolean

    private external fun nativeChar(codePoint: Int)

    private external fun nativeKey(keyCode: Int)
}
