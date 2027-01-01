/*
  Copyright (C) 2003 - 2027  Razvan Cojocaru <razvanc@mailbox.org>

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; either version 2 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
  MA 02110-1301, USA.
*/

#include <cctype>
#include <chmlistctrl.h>
#include <hhcparser.h>
#include <wx/html/htmlpars.h>
#include <wx/wx.h>
#include <wxstringutils.h>

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

HHCParser::HHCParser(wxFontEncoding enc, wxTreeCtrl* tree, CHMListCtrl* list) : _tree(tree), _list(list), _enc(enc)
{
    if (_tree)
        _parents[_level] = _tree->GetRootItem();
}

void HHCParser::parse(const char* chunk)
{
    while (*chunk) {
        switch (*chunk) {
        case '\"':
            _inquote = !_inquote;
            break;

        case '<':
            if (!_inquote) {
                _intag = true;
                _tag   = "";
                ++chunk;
                continue;
            }
            // fallthrough

        case '>':
            if (!_inquote) {
                handleTag(_tag);
                _intag = false;
                ++chunk;
                continue;
            }
            // fallthrough
        }

        if (_intag)
            _tag += *chunk;
        ++chunk;
    }
}

void HHCParser::handleTag(const std::string& tag)
{
    constexpr auto TIME_TO_YIELD = 1024;

    if (tag.empty())
        return;

    ++_counter;

    if ((_counter % TIME_TO_YIELD) == 0) {
        wxYield();
        _counter = 0;
    }

    size_t i;
    for (i = 0; i < tag.length(); ++i) {
        if (isspace(tag[i]))
            continue;
        else
            break;
    }

    if (i == tag.length())
        return;

    std::string tagName;

    for (; i != tag.length(); ++i) {
        if (!isspace(tag[i]))
            tagName += tolower(tag[i]);
        else
            break;
    }

    if (_inobject) {
        if (tagName == "/object") {
            _inobject = false;

            if (!_value.empty() && _value[0] != '/')
                _value = "/" + _value;

            auto name  = CURRENT_CHAR_STRING(_name.c_str());
            auto value = CURRENT_CHAR_STRING(_value.c_str());

            if (_htmlChars) {
                wxHtmlEntitiesParser entities;

                // HHC Arabic labels use Latin-1 entities for bytes in the archive charset.
                name       = entities.Parse(name);
                value      = entities.Parse(value);
                _htmlChars = false;
            }

            name = translateEncoding(name, _enc);

            addToTree(name, value);
            addToList(name, value);

        } else if (tagName == "param") {
            std::string name, value;
            auto        special = getParameters(tag.c_str() + i, name, value);

            if (name == "name" && _name.empty()) {
                _name      = value;
                _htmlChars = _htmlChars || special;
            } else if (name == "local" && _value.empty()) {
                _value     = value;
                _htmlChars = _htmlChars || special;
            }
        }

    } else {
        if (tagName == "ul") {
            if (_level + 1 < static_cast<int>(TREE_BUF_SIZE))
                ++_level;
        } else if (tagName == "/ul") {
            if (_level > 0)
                --_level;
        } else if (tagName == "object") {
            _name = _value = "";
            _inobject      = true;
        }
    }
}

bool HHCParser::getParameters(const char* input, std::string& name, std::string& value)
{
    auto lower = false, modify = false;

    name = value = "";

    while (*input) {
        std::string tmpstr;

        while (*input && isspace(*input))
            ++input;

        while (*input && !isspace(*input) && *input != '=') {
            tmpstr += tolower(*input);
            ++input;
        }

        while (*input && isspace(*input))
            ++input;

        if (*input) {
            if (*input != '=')
                return modify;
            else
                ++input;
        }

        if (tmpstr == "name")
            lower = true;
        else if (tmpstr == "value")
            lower = false;
        else {
            // now skip value.
            while (*input && isspace(*input))
                ++input;

            if (*input == '\"') {
                ++input;
                while (*input && *input != '\"')
                    ++input;
                if (*input == '\"')
                    ++input;
            } else {
                while (*input && !isspace(*input))
                    ++input;
            }
            continue;
        }

        while (*input && isspace(*input))
            ++input;

        if (*input == '\"') {
            ++input;
            while (*input && *input != '\"') {
                if (lower)
                    name += tolower(*input++);
                else {
                    if (*input == '&')
                        modify = true;
                    value += *input++;
                }
            }

            if (*input == '\"')
                ++input;
        } else {
            while (*input && !isspace(*input))
                if (lower)
                    name += tolower(*input++);
                else {
                    if (*input == '&')
                        modify = true;
                    value += *input++;
                }
        }
    }

    return modify;
}

void HHCParser::addToTree(const wxString& name, const wxString& value)
{
    if (!_tree)
        return;

    if (!name.IsEmpty()) {
        auto parentIndex = _level ? _level - 1 : 0;

        while (parentIndex > 0 && !_parents[parentIndex].IsOk())
            --parentIndex;

        if (!_parents[parentIndex].IsOk())
            _parents[parentIndex] = _tree->GetRootItem();

        _parents[_level] = _tree->AppendItem(_parents[parentIndex], name, 2, 2, new URLTreeItem(value));

        if (!_level)
            _parents[0] = _tree->GetRootItem();
        else {
            if (_tree->GetItemImage(_parents[parentIndex]) != 0) {
                _tree->SetItemImage(_parents[parentIndex], 0, wxTreeItemIcon_Normal);
                _tree->SetItemImage(_parents[parentIndex], 0, wxTreeItemIcon_Selected);
                _tree->SetItemImage(_parents[parentIndex], 1, wxTreeItemIcon_Expanded);
            }
        }
    }
}

void HHCParser::addToList(const wxString& name, const wxString& value)
{
    if (!_list)
        return;

    if (!name.IsEmpty() && !value.IsEmpty())
        _list->AddPairItem(name, value);
}
