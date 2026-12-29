// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <iostream>
#include <string_view>
#include <vector>

#include <QApplication>
#include <QLineEdit>
#include <QPoint>
#include <QSize>
#include <QTextCursor>
#include <QTextEdit>

#include "core/core.h"
#include "lichii/applets/qt_software_keyboard.h"
#include "lichii/util/controller_navigation.h"

namespace Core::Frontend {
SoftwareKeyboardApplet::~SoftwareKeyboardApplet() = default;
}

namespace {

int failures = 0;
int checks = 0;

std::string Hex(std::u16string_view text) {
    std::string out;
    constexpr char digits[] = "0123456789abcdef";
    for (const char16_t unit : text) {
        if (!out.empty()) {
            out += ' ';
        }
        out += digits[(unit >> 12) & 0xF];
        out += digits[(unit >> 8) & 0xF];
        out += digits[(unit >> 4) & 0xF];
        out += digits[unit & 0xF];
    }
    return out;
}

void Check(bool condition, std::string_view label, std::string_view detail = {}) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL " << label;
        if (!detail.empty()) {
            std::cerr << ": " << detail;
        }
        std::cerr << '\n';
    }
}

Core::Frontend::KeyboardInitializeParameters NormalParams(std::u16string text, s32 cursor,
                                                           Service::AM::Frontend::SwkbdTextDrawType draw) {
    Core::Frontend::KeyboardInitializeParameters params{};
    params.initial_text = std::move(text);
    params.initial_cursor_position = cursor;
    params.max_text_length = 64;
    params.min_text_length = 0;
    params.type = Service::AM::Frontend::SwkbdType::Qwerty;
    params.password_mode = Service::AM::Frontend::SwkbdPasswordMode::Disabled;
    params.text_draw_type = draw;
    params.enable_backspace_button = true;
    params.enable_return_button = true;
    return params;
}

struct InlineFixture {
    Core::System system;
    QtSoftwareKeyboardDialog dialog;
    bool received = false;
    Service::AM::Frontend::SwkbdReplyType type{};
    std::u16string text;
    s32 cursor = -1;

    explicit InlineFixture(std::u16string text_, s32 cursor_) : dialog(nullptr, system, true, [&] {
        auto params = NormalParams(text_, cursor_, Service::AM::Frontend::SwkbdTextDrawType::Line);
        return params;
    }()) {
        QObject::connect(&dialog, &QtSoftwareKeyboardDialog::SubmitInlineText, &dialog,
                         [this](Service::AM::Frontend::SwkbdReplyType reply_type,
                                std::u16string submitted_text, s32 cursor_position) {
                             received = true;
                             type = reply_type;
                             text = std::move(submitted_text);
                             cursor = cursor_position;
                         });
        Core::Frontend::InlineAppearParameters appear{};
        appear.max_text_length = 64;
        appear.min_text_length = 0;
        appear.key_top_scale_x = 1.0f;
        appear.key_top_scale_y = 1.0f;
        appear.type = Service::AM::Frontend::SwkbdType::Qwerty;
        appear.enable_backspace_button = true;
        appear.enable_return_button = true;
        dialog.ShowInlineKeyboard(appear, QPoint(0, 0), QSize(800, 600));
        dialog.InlineTextChanged({std::move(text_), cursor_});
    }

    void Move(ControllerNavAction action) {
        received = false;
        cursor = -1;
        dialog.HandleControllerAction(action);
    }
};

void ExpectInline(InlineFixture& fixture, ControllerNavAction action, bool should_emit, s32 expected_cursor,
                  std::u16string_view original, std::string label) {
    fixture.Move(action);
    Check(fixture.received == should_emit, label + " emit",
          "received=" + std::to_string(fixture.received));
    if (should_emit && fixture.received) {
        Check(fixture.type == Service::AM::Frontend::SwkbdReplyType::MovedCursor, label + " reply type");
        Check(fixture.text == original, label + " text preserved", Hex(fixture.text));
        Check(fixture.cursor == expected_cursor, label + " cursor",
              "expected=" + std::to_string(expected_cursor) + " actual=" + std::to_string(fixture.cursor));
    }
}

void TestInline(std::u16string text, std::vector<s32> forward, std::vector<s32> backward,
                std::string_view name) {
    const s32 end = static_cast<s32>(text.size());
    {
        InlineFixture fixture(text, 0);
        s32 cursor = 0;
        for (const s32 expected : forward) {
            fixture.dialog.InlineTextChanged({text, cursor});
            ExpectInline(fixture, ControllerNavAction::PageNext, true, expected, text,
                         std::string(name) + " right " + std::to_string(cursor) + "->" +
                             std::to_string(expected));
            cursor = expected;
        }
        fixture.dialog.InlineTextChanged({text, cursor});
        ExpectInline(fixture, ControllerNavAction::PageNext, false, cursor, text,
                     std::string(name) + " right at end");
    }
    {
        InlineFixture fixture(text, end);
        s32 cursor = end;
        for (const s32 expected : backward) {
            fixture.dialog.InlineTextChanged({text, cursor});
            ExpectInline(fixture, ControllerNavAction::PagePrev, true, expected, text,
                         std::string(name) + " left " + std::to_string(cursor) + "->" +
                             std::to_string(expected));
            cursor = expected;
        }
        fixture.dialog.InlineTextChanged({text, cursor});
        ExpectInline(fixture, ControllerNavAction::PagePrev, false, cursor, text,
                     std::string(name) + " left at start");
    }
}

void TestLine(std::u16string text, std::vector<s32> forward, std::vector<s32> backward,
              std::string_view name) {
    const s32 end = static_cast<s32>(text.size());
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(text, 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        Check(edit != nullptr, std::string(name) + " line edit exists");
        if (!edit) {
            return;
        }
        edit->setCursorPosition(0);
        for (const s32 expected : forward) {
            dialog.HandleControllerAction(ControllerNavAction::PageNext);
            Check(edit->cursorPosition() == expected,
                  std::string(name) + " line right cursor",
                  "expected=" + std::to_string(expected) +
                      " actual=" + std::to_string(edit->cursorPosition()));
        }
        Check(edit->cursorPosition() == end, std::string(name) + " line right at end");
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(text, end, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        Check(edit != nullptr, std::string(name) + " line edit exists left");
        if (!edit) {
            return;
        }
        edit->setCursorPosition(end);
        for (const s32 expected : backward) {
            dialog.HandleControllerAction(ControllerNavAction::PagePrev);
            Check(edit->cursorPosition() == expected,
                  std::string(name) + " line left cursor",
                  "expected=" + std::to_string(expected) +
                      " actual=" + std::to_string(edit->cursorPosition()));
        }
        Check(edit->cursorPosition() == 0, std::string(name) + " line left at start");
    }
}

void TestBox(std::u16string text, std::vector<s32> forward, std::vector<s32> backward,
             std::string_view name) {
    const s32 end = static_cast<s32>(text.size());
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(text, 0, Service::AM::Frontend::SwkbdTextDrawType::Box));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QTextEdit*>(QStringLiteral("text_edit_osk"));
        Check(edit != nullptr, std::string(name) + " text edit exists");
        if (!edit) {
            return;
        }
        QTextCursor start_cursor = edit->textCursor();
        start_cursor.setPosition(0);
        edit->setTextCursor(start_cursor);
        for (const s32 expected : forward) {
            dialog.HandleControllerAction(ControllerNavAction::PageNext);
            Check(edit->textCursor().position() == expected,
                  std::string(name) + " box right cursor",
                  "expected=" + std::to_string(expected) +
                      " actual=" + std::to_string(edit->textCursor().position()));
        }
        Check(edit->textCursor().position() == end, std::string(name) + " box right at end");
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(text, end, Service::AM::Frontend::SwkbdTextDrawType::Box));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QTextEdit*>(QStringLiteral("text_edit_osk"));
        Check(edit != nullptr, std::string(name) + " text edit exists left");
        if (!edit) {
            return;
        }
        QTextCursor end_cursor = edit->textCursor();
        end_cursor.setPosition(end);
        edit->setTextCursor(end_cursor);
        for (const s32 expected : backward) {
            dialog.HandleControllerAction(ControllerNavAction::PagePrev);
            Check(edit->textCursor().position() == expected,
                  std::string(name) + " box left cursor",
                  "expected=" + std::to_string(expected) +
                      " actual=" + std::to_string(edit->textCursor().position()));
        }
        Check(edit->textCursor().position() == 0, std::string(name) + " box left at start");
    }
}

void TestLineSelection() {
    const std::u16string emoji = u"a\U0001F600b";
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(emoji, 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        Check(edit != nullptr, "line selection edit exists");
        if (!edit) {
            return;
        }
        edit->setSelection(1, 2);
        Check(edit->hasSelectedText() && edit->cursorPosition() == 3,
              "line selection emoji established");
        dialog.HandleControllerAction(ControllerNavAction::PagePrev);
        Check(edit->cursorPosition() == 1 && !edit->hasSelectedText(),
              "line selection emoji left skips pair and clears selection",
              "cursor=" + std::to_string(edit->cursorPosition()) +
                  " selected=" + std::to_string(edit->hasSelectedText()));
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(emoji, 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        if (!edit) {
            return;
        }
        edit->setSelection(1, 2);
        dialog.HandleControllerAction(ControllerNavAction::PageNext);
        Check(edit->cursorPosition() == 4 && !edit->hasSelectedText(),
              "line selection emoji right clears and moves one character",
              "cursor=" + std::to_string(edit->cursorPosition()) +
                  " selected=" + std::to_string(edit->hasSelectedText()));
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(emoji, 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        if (!edit) {
            return;
        }
        edit->setSelection(1, 3);
        Check(edit->cursorPosition() == 4, "line selection emoji+b established");
        dialog.HandleControllerAction(ControllerNavAction::PagePrev);
        Check(edit->cursorPosition() == 3 && !edit->hasSelectedText(),
              "line selection emoji+b left clears and moves one character",
              "cursor=" + std::to_string(edit->cursorPosition()) +
                  " selected=" + std::to_string(edit->hasSelectedText()));
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(u"abc", 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        if (!edit) {
            return;
        }
        edit->setSelection(0, 2);
        Check(edit->cursorPosition() == 2, "line selection normal established");
        dialog.HandleControllerAction(ControllerNavAction::PagePrev);
        Check(edit->cursorPosition() == 1 && !edit->hasSelectedText(),
              "line selection normal left clears and moves one character",
              "cursor=" + std::to_string(edit->cursorPosition()) +
                  " selected=" + std::to_string(edit->hasSelectedText()));
    }
    {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(emoji, 0, Service::AM::Frontend::SwkbdTextDrawType::Line));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QLineEdit*>(QStringLiteral("line_edit_osk"));
        if (!edit) {
            return;
        }
        edit->setSelection(1, 3);
        dialog.HandleControllerAction(ControllerNavAction::PageNext);
        Check(edit->cursorPosition() == 4 && !edit->hasSelectedText(),
              "line selection emoji+b right clears selection at end",
              "cursor=" + std::to_string(edit->cursorPosition()) +
                  " selected=" + std::to_string(edit->hasSelectedText()));
    }
}

void TestBoxSelection() {
    const std::u16string emoji = u"a\U0001F600b";
    for (const bool left : {true, false}) {
        Core::System system;
        QtSoftwareKeyboardDialog dialog(
            nullptr, system, false,
            NormalParams(emoji, 0, Service::AM::Frontend::SwkbdTextDrawType::Box));
        dialog.ShowNormalKeyboard(QPoint(0, 0), QSize(800, 600));
        auto* edit = dialog.findChild<QTextEdit*>(QStringLiteral("text_edit_osk"));
        Check(edit != nullptr, "box selection edit exists");
        if (!edit) {
            return;
        }
        QTextCursor cursor = edit->textCursor();
        cursor.setPosition(1);
        cursor.setPosition(3, QTextCursor::KeepAnchor);
        edit->setTextCursor(cursor);
        Check(edit->textCursor().hasSelection(), "box selection emoji established");
        dialog.HandleControllerAction(left ? ControllerNavAction::PagePrev
                                           : ControllerNavAction::PageNext);
        const s32 expected = left ? 1 : 3;
        Check(edit->textCursor().position() == expected && !edit->textCursor().hasSelection(),
              left ? "box selection emoji left collapses to start"
                   : "box selection emoji right collapses to end",
              "expected=" + std::to_string(expected) +
                  " cursor=" + std::to_string(edit->textCursor().position()) +
                  " selected=" + std::to_string(edit->textCursor().hasSelection()));
    }
}

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    const std::u16string emoji = u"a\U0001F600b";
    TestInline(emoji, {1, 3, 4}, {3, 1, 0}, "inline emoji");
    TestLine(emoji, {1, 3, 4}, {3, 1, 0}, "line emoji");
    TestBox(emoji, {1, 3, 4}, {3, 1, 0}, "box emoji");

    const std::u16string mixed = u"a\U0001F600\u4E2D\U0001D11E";
    TestInline(mixed, {1, 3, 4, 6}, {4, 3, 1, 0}, "inline mixed");
    TestLine(mixed, {1, 3, 4, 6}, {4, 3, 1, 0}, "line mixed");
    TestBox(mixed, {1, 3, 4, 6}, {4, 3, 1, 0}, "box mixed");

    TestInline(u"abc", {1, 2, 3}, {2, 1, 0}, "inline normal");
    TestLine(u"abc", {1, 2, 3}, {2, 1, 0}, "line normal");
    TestBox(u"abc", {1, 2, 3}, {2, 1, 0}, "box normal");

    TestInline(u"\U0001F600\U0001F601", {2, 4}, {2, 0}, "inline adjacent pairs");
    TestLine(u"\U0001F600\U0001F601", {2, 4}, {2, 0}, "line adjacent pairs");

    const std::u16string lone_high{u'a', char16_t{0xD840}, u'b'};
    const std::u16string lone_low{u'a', char16_t{0xDC00}, u'b'};
    TestInline(lone_high, {1, 2, 3}, {2, 1, 0}, "inline lone high");
    TestLine(lone_high, {1, 2, 3}, {2, 1, 0}, "line lone high");
    TestInline(lone_low, {1, 2, 3}, {2, 1, 0}, "inline lone low");
    TestLine(lone_low, {1, 2, 3}, {2, 1, 0}, "line lone low");

    TestLineSelection();
    TestBoxSelection();

    std::cout << (checks - failures) << '/' << checks << " checks passed\n";
    return failures == 0 ? 0 : 1;
}
