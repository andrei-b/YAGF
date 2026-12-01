#pragma once

#include <QCoreApplication>
#include <QString>

namespace yagf::ui {

inline QString layoutRoleLabel(const QString &role)
{
    if (role == "text") return QCoreApplication::translate("LayoutRoles", "Body text");
    if (role == "title") return QCoreApplication::translate("LayoutRoles", "Document title");
    if (role == "heading") return QCoreApplication::translate("LayoutRoles", "Heading");
    if (role == "caption") return QCoreApplication::translate("LayoutRoles", "Caption");
    if (role == "header") return QCoreApplication::translate("LayoutRoles", "Page header");
    if (role == "footer") return QCoreApplication::translate("LayoutRoles", "Page footer");
    if (role == "footnote") return QCoreApplication::translate("LayoutRoles", "Footnote");
    if (role == "list_item") return QCoreApplication::translate("LayoutRoles", "List item");
    if (role == "code") return QCoreApplication::translate("LayoutRoles", "Code");
    if (role == "abstract") return QCoreApplication::translate("LayoutRoles", "Abstract");
    if (role == "reference") return QCoreApplication::translate("LayoutRoles", "Reference");
    if (role == "table") return QCoreApplication::translate("LayoutRoles", "Table");
    return QCoreApplication::translate("LayoutRoles", "Automatic role");
}

} // namespace yagf::ui
