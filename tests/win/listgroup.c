/*
 * Groups and tiles in list views, which only version 6 of the common controls has.
 */
#define _WIN32_WINNT 0x0601
#define _WIN32_IE 0x0900
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include "wintest.h"

#define COUNT 9
/* the groups of the items: A = 10, B = 20, C = 30 */
static const int item_groups[COUNT] = { 20, 10, 30, 20, 10, 10, 30, 20, I_GROUPIDNONE };
static HWND parent, list;
static HMODULE comctl;

static struct { int count, id; UINT new_state, old_state; } group_info;
static struct { int count, item, subitem; } link_click;
static int group_draws, group_ids[8], callbacks;
static DWORD draw_result;

typedef struct { NMHDR hdr; int id; UINT new_state, old_state; } NMGROUP;

static LRESULT CALLBACK parent_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NOTIFY)
    {
        NMHDR *hdr = (NMHDR *)lp;

        if (hdr->code == (UINT)LVN_FIRST - 88)
        {
            NMGROUP *info = (NMGROUP *)lp;
            group_info.count++;
            group_info.id = info->id;
            group_info.new_state = info->new_state;
            group_info.old_state = info->old_state;
        }
        else if (hdr->code == LVN_LINKCLICK)
        {
            NMLVLINK *info = (NMLVLINK *)lp;
            link_click.count++;
            link_click.item = info->iItem;
            link_click.subitem = info->iSubItem;
        }
        else if (hdr->code == NM_CUSTOMDRAW)
        {
            NMLVCUSTOMDRAW *info = (NMLVCUSTOMDRAW *)lp;
            if (info->dwItemType == LVCDI_GROUP && info->nmcd.dwDrawStage == CDDS_PREPAINT)
            {
                if (group_draws < 8) group_ids[group_draws] = (int)info->nmcd.dwItemSpec;
                group_draws++;
                return draw_result;
            }
        }
        else if (hdr->code == LVN_GETDISPINFOW)
        {
            NMLVDISPINFOW *info = (NMLVDISPINFOW *)lp;
            if (info->item.mask & LVIF_GROUPID)
            {
                callbacks++;
                info->item.iGroupId = 30;
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT send_msg(UINT msg, WPARAM wp, LPARAM lp)
{
    return SendMessageW(list, msg, wp, lp);
}

static void create_list(DWORD view)
{
    LVCOLUMNW column = { LVCF_WIDTH | LVCF_TEXT, 0, 100, (WCHAR *)L"Name" };
    int i;

    list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_SHOWSELALWAYS | view, 0, 0, 300, 400,
                           parent, (HMENU)5, NULL, NULL);
    CHECK(!!list, "no list view, error %lu", GetLastError());
    send_msg(LVM_INSERTCOLUMNW, 0, (LPARAM)&column);
    column.pszText = (WCHAR *)L"Value";
    send_msg(LVM_INSERTCOLUMNW, 1, (LPARAM)&column);
    for (i = 0; i < COUNT; i++)
    {
        WCHAR text[20];
        LVITEMW item = { LVIF_TEXT | LVIF_GROUPID, i };
        wsprintfW(text, L"item %d", i);
        item.pszText = text;
        item.iGroupId = item_groups[i];
        CHECK(send_msg(LVM_INSERTITEMW, 0, (LPARAM)&item) == i, "item %d not inserted", i);
    }
}

static int insert_group(int index, int id, const WCHAR *header, UINT state)
{
    LVGROUP group = { sizeof(group), LVGF_HEADER | LVGF_GROUPID | LVGF_STATE };

    group.pszHeader = (WCHAR *)header;
    group.iGroupId = id;
    group.state = group.stateMask = state;
    return send_msg(LVM_INSERTGROUP, index, (LPARAM)&group);
}

static void insert_groups(void)
{
    int ret;

    ret = insert_group(-1, 10, L"Group A", 0);
    CHECK(ret == 0, "got %d", ret);
    ret = insert_group(-1, 20, L"Group B", LVGS_COLLAPSIBLE);
    CHECK(ret == 1, "got %d", ret);
    ret = insert_group(-1, 30, L"Group C", LVGS_COLLAPSIBLE);
    CHECK(ret == 2, "got %d", ret);
    /* has no items */
    ret = insert_group(-1, 40, L"Group D", 0);
    CHECK(ret == 3, "got %d", ret);
}

static RECT item_rect(int item)
{
    RECT rect = { LVIR_BOUNDS };
    CHECK(send_msg(LVM_GETITEMRECT, item, (LPARAM)&rect), "no rectangle for item %d", item);
    return rect;
}

static RECT group_rect(int id, int part)
{
    RECT rect = { 0, part };
    CHECK(send_msg(LVM_GETGROUPRECT, id, (LPARAM)&rect), "no rectangle %d for group %d", part, id);
    return rect;
}

static int top_of(int item)
{
    return item_rect(item).top;
}

static void click(int x, int y, WPARAM keys)
{
    send_msg(WM_LBUTTONDOWN, MK_LBUTTON | keys, MAKELPARAM(x, y));
    send_msg(WM_LBUTTONUP, keys, MAKELPARAM(x, y));
}

static int hit_test(int x, int y, UINT *flags, UINT msg)
{
    LVHITTESTINFO info = { { x, y } };
    int ret = send_msg(msg, -1, (LPARAM)&info);
    CHECK(ret == info.iItem, "returned %d, item %d", ret, info.iItem);
    CHECK(info.iGroup == -1, "group %d", info.iGroup);
    *flags = info.flags;
    return ret;
}

static void test_old_version(void)
{
    LRESULT ret;

    create_list(LVS_REPORT);
    CHECK(insert_group(-1, 10, L"A", 0) == 0, "a group was inserted");
    ret = send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    CHECK(ret == 0, "got %d", (int)ret);
    CHECK(!send_msg(LVM_ISGROUPVIEWENABLED, 0, 0), "groups are enabled");
    CHECK(!send_msg(LVM_HASGROUP, 10, 0), "there is a group");
    ret = send_msg(LVM_SETVIEW, LV_VIEW_TILE, 0);
    CHECK(ret == -1, "got %d", (int)ret);
    CHECK(top_of(1) > top_of(0) && top_of(8) > top_of(7), "the items aren't in order");
    DestroyWindow(list);
}

static void test_messages(void)
{
    LVGROUP group = { sizeof(group) };
    WCHAR buffer[20], small[4];
    LVGROUPMETRICS metrics = { sizeof(metrics), LVGMF_BORDERSIZE };
    LVITEMW item = { 0 };
    LRESULT ret;
    int before;

    create_list(LVS_REPORT);
    before = top_of(1);
    CHECK(!send_msg(LVM_ISGROUPVIEWENABLED, 0, 0), "enabled at first");
    CHECK(!send_msg(LVM_GETGROUPCOUNT, 0, 0), "there are groups");
    insert_groups();
    CHECK(send_msg(LVM_GETGROUPCOUNT, 0, 0) == 4, "wrong number of groups");
    CHECK(top_of(1) == before, "groups are shown before they are enabled");
    ret = send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    ret = send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    CHECK(ret == 0, "got %d", (int)ret);
    CHECK(send_msg(LVM_ISGROUPVIEWENABLED, 0, 0), "not enabled");
    CHECK(top_of(1) < top_of(0), "no groups shown");

    CHECK(send_msg(LVM_HASGROUP, 20, 0) == 1, "group 20 not found");
    CHECK(!send_msg(LVM_HASGROUP, 21, 0), "found group 21");
    ret = insert_group(-1, 20, L"twice", 0);
    CHECK(ret == -1, "got %d", (int)ret);
    group.cbSize = 12;
    ret = send_msg(LVM_INSERTGROUP, -1, (LPARAM)&group);
    CHECK(ret == -1, "got %d", (int)ret);

    /* with a buffer the text is copied, without one a pointer is returned */
    group.cbSize = sizeof(group);
    group.mask = LVGF_HEADER | LVGF_GROUPID | LVGF_STATE | LVGF_ITEMS | LVGF_ALIGN;
    group.pszHeader = buffer;
    group.cchHeader = 20;
    group.stateMask = ~0u;
    ret = send_msg(LVM_GETGROUPINFO, 20, (LPARAM)&group);
    CHECK(ret == 20, "got %d", (int)ret);
    CHECK(group.pszHeader == buffer && !lstrcmpW(buffer, L"Group B"), "wrong header");
    CHECK(group.iGroupId == 20, "wrong id %d", group.iGroupId);
    CHECK(group.state == LVGS_COLLAPSIBLE, "wrong state %#x", group.state);
    CHECK(group.cItems == 3, "wrong number of items %d", group.cItems);
    CHECK(group.iFirstItem == 0, "wrong item %d", group.iFirstItem);
    CHECK(group.uAlign == LVGA_HEADER_LEFT, "wrong alignment %#x", group.uAlign);
    group.mask = LVGF_HEADER;
    group.pszHeader = small;
    group.cchHeader = 4;
    ret = send_msg(LVM_GETGROUPINFO, 20, (LPARAM)&group);
    CHECK(ret == 20 && !lstrcmpW(small, L"Gro"), "text not truncated");
    group.pszHeader = NULL;
    group.cchHeader = 0;
    ret = send_msg(LVM_GETGROUPINFO, 20, (LPARAM)&group);
    CHECK(ret == 20 && group.pszHeader && !lstrcmpW(group.pszHeader, L"Group B"), "no pointer");
    ret = send_msg(LVM_GETGROUPINFO, 21, (LPARAM)&group);
    CHECK(ret == -1, "got %d", (int)ret);
    group.mask = LVGF_GROUPID;
    ret = send_msg(LVM_GETGROUPINFOBYINDEX, 2, (LPARAM)&group);
    CHECK(ret == 1 && group.iGroupId == 30, "got %d, id %d", (int)ret, group.iGroupId);
    ret = send_msg(LVM_GETGROUPINFOBYINDEX, 4, (LPARAM)&group);
    CHECK(!ret, "got %d", (int)ret);

    /* the first version of the structure */
    group.cbSize = LVGROUP_V5_SIZE;
    group.mask = LVGF_HEADER | LVGF_SUBTITLE;
    group.pszHeader = buffer;
    group.cchHeader = 20;
    group.pszSubtitle = (WCHAR *)1;
    ret = send_msg(LVM_GETGROUPINFO, 10, (LPARAM)&group);
    CHECK(ret == 10 && !lstrcmpW(buffer, L"Group A"), "wrong header");
    CHECK(group.pszSubtitle == (WCHAR *)1, "wrote behind the structure");
    group.cbSize = sizeof(group);

    /* flags can be set without a mask */
    group.mask = LVGF_STATE;
    group.state = LVGS_COLLAPSED;
    group.stateMask = 0;
    ret = send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    CHECK(ret == 20, "got %d", (int)ret);
    ret = send_msg(LVM_GETGROUPSTATE, 20, ~0u);
    CHECK(ret == (LVGS_COLLAPSED | LVGS_COLLAPSIBLE), "got %#x", (int)ret);
    group.state = 0;
    group.stateMask = LVGS_COLLAPSED;
    send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    ret = send_msg(LVM_GETGROUPSTATE, 20, ~0u);
    CHECK(ret == LVGS_COLLAPSIBLE, "got %#x", (int)ret);
    ret = send_msg(LVM_GETGROUPSTATE, 20, LVGS_COLLAPSED);
    CHECK(ret == 0, "got %#x", (int)ret);
    ret = send_msg(LVM_SETGROUPINFO, 21, (LPARAM)&group);
    CHECK(ret == -1, "got %d", (int)ret);
    ret = send_msg(LVM_GETFOCUSEDGROUP, 0, 0);
    CHECK(ret == -1, "got %d", (int)ret);

    /* items keep their group when its id changes */
    group.mask = LVGF_GROUPID;
    group.iGroupId = 25;
    ret = send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    CHECK(ret == 25, "got %d", (int)ret);
    item.mask = LVIF_GROUPID;
    item.iItem = 3;
    CHECK(send_msg(LVM_GETITEMW, 0, (LPARAM)&item) && item.iGroupId == 25, "wrong group %d", item.iGroupId);
    item.iItem = 8;
    CHECK(send_msg(LVM_GETITEMW, 0, (LPARAM)&item) && item.iGroupId == I_GROUPIDNONE, "wrong group %d", item.iGroupId);
    item.iItem = 1;
    CHECK(send_msg(LVM_GETITEMW, 0, (LPARAM)&item) && item.iGroupId == 10, "wrong group %d", item.iGroupId);

    metrics.Left = metrics.Top = metrics.Right = metrics.Bottom = 99;
    send_msg(LVM_GETGROUPMETRICS, 0, (LPARAM)&metrics);
    CHECK(metrics.Bottom != 99, "no metrics");
    before = top_of(0);
    metrics.Bottom += 20;
    send_msg(LVM_SETGROUPMETRICS, 0, (LPARAM)&metrics);
    CHECK(top_of(0) == before + 20, "moved from %d to %d", before, top_of(0));

    ret = send_msg(LVM_REMOVEGROUP, 21, 0);
    CHECK(ret == -1, "got %d", (int)ret);
    ret = send_msg(LVM_REMOVEGROUP, 25, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    CHECK(send_msg(LVM_GETGROUPCOUNT, 0, 0) == 3, "wrong number of groups");
    send_msg(LVM_REMOVEALLGROUPS, 0, 0);
    CHECK(send_msg(LVM_GETGROUPCOUNT, 0, 0) == 0, "wrong number of groups");
    ret = send_msg(LVM_ENABLEGROUPVIEW, FALSE, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    CHECK(top_of(1) > top_of(0), "the items aren't in order");
    DestroyWindow(list);

    list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | LVS_REPORT | LVS_OWNERDATA, 0, 0, 300, 400, parent, NULL,
                           NULL, NULL);
    ret = send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    CHECK(ret == -1, "got %d", (int)ret);
    DestroyWindow(list);
}

static void check_order(const int *items, int count)
{
    int i, y = 0;

    for (i = 0; i < count; i++)
    {
        RECT rect = item_rect(items[i]);
        CHECK(rect.top >= y, "item %d at %ld, the last one ends at %d", items[i], rect.top, y);
        y = rect.bottom;
    }
}

static int WINAPI compare_groups(int first, int second, void *data)
{
    CHECK(data == (void *)0x1234, "wrong data %p", data);
    return second - first;
}

static int CALLBACK compare_items(LPARAM first, LPARAM second, LPARAM param)
{
    return second - first;
}

static void test_report(void)
{
    static const int order[] = { 1, 4, 5, 0, 3, 7, 2, 6 }, sorted[] = { 2, 6, 0, 3, 7, 1, 4, 5 };
    static const int reversed[] = { 1, 4, 5, 0, 3, 7, 2, 6 };
    LVINSERTGROUPSORTED insert = { compare_groups, (void *)0x1234, { sizeof(LVGROUP), LVGF_GROUPID } };
    LVGROUP group = { sizeof(group) };
    LVITEMW item = { 0 };
    int i, height, width, id, y;
    RECT rect, header, whole;
    UINT flags;
    LRESULT ret;

    create_list(LVS_REPORT);
    insert_groups();
    send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    check_order(order, ARRAYSIZE(order));

    rect = item_rect(1);
    height = rect.bottom - rect.top;
    header = group_rect(10, LVGGR_HEADER);
    CHECK(header.bottom == rect.top, "header ends at %ld, item starts at %ld", header.bottom, rect.top);
    CHECK(header.bottom - header.top > height, "the header is only %ld high", header.bottom - header.top);
    whole = group_rect(10, LVGGR_GROUP);
    CHECK(whole.top == header.top && whole.bottom == rect.top + 3 * height, "group from %ld to %ld", whole.top,
          whole.bottom);
    CHECK(top_of(4) == rect.top + height, "the items aren't next to each other");
    whole = group_rect(20, LVGGR_LABEL);
    CHECK(whole.bottom <= item_rect(0).top && whole.top > item_rect(5).top && whole.right - whole.left < 200,
          "wrong label (%ld,%ld)-(%ld,%ld)", whole.left, whole.top, whole.right, whole.bottom);
    rect.top = LVGGR_GROUP;
    CHECK(!send_msg(LVM_GETGROUPRECT, 21, (LPARAM)&rect), "got a rectangle");

    /* subitems */
    rect.top = 1;
    rect.left = LVIR_BOUNDS;
    CHECK(send_msg(LVM_GETSUBITEMRECT, 0, (LPARAM)&rect), "no rectangle");
    CHECK(rect.top == top_of(0) && rect.left == 100, "subitem at %ld, %ld", rect.left, rect.top);

    /* hit tests */
    rect = item_rect(0);
    id = hit_test(8, rect.top + 3, &flags, LVM_HITTEST);
    CHECK(id == 0 && (flags & LVHT_ONITEM), "got %d, flags %#x", id, flags);
    header = group_rect(20, LVGGR_LABEL);
    id = hit_test(header.left + 2, header.top + 2, &flags, LVM_HITTEST);
    CHECK(id == 20 && flags == LVHT_EX_GROUP_HEADER, "got %d, flags %#x", id, flags);
    id = hit_test(header.left + 2, header.top + 2, &flags, LVM_SUBITEMHITTEST);
    CHECK(id == 20 && flags == LVHT_EX_GROUP_HEADER, "got %d, flags %#x", id, flags);
    id = hit_test(280, rect.top + 3, &flags, LVM_HITTEST);
    CHECK(id == 20 && flags == LVHT_EX_GROUP_BACKGROUND, "got %d, flags %#x", id, flags);
    {
        /* programs that don't ask for groups don't get them */
        LVHITTESTINFO info = { { header.left + 2, header.top + 2 } };
        ret = send_msg(LVM_HITTEST, 0, (LPARAM)&info);
        CHECK(ret == -1 && info.flags == LVHT_NOWHERE, "got %d, flags %#x", (int)ret, info.flags);
    }

    /* the keys follow the order on the screen */
    item.stateMask = item.state = LVIS_FOCUSED | LVIS_SELECTED;
    send_msg(LVM_SETITEMSTATE, 1, (LPARAM)&item);
    for (i = 1; i < ARRAYSIZE(order); i++)
    {
        send_msg(WM_KEYDOWN, VK_DOWN, 0);
        ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
        CHECK(ret == order[i], "%d: focus is on %d", i, (int)ret);
    }
    send_msg(WM_KEYDOWN, VK_DOWN, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 6, "focus is on %d", (int)ret);
    send_msg(WM_KEYDOWN, VK_UP, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 2, "focus is on %d", (int)ret);
    send_msg(WM_KEYDOWN, VK_HOME, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 1, "focus is on %d", (int)ret);
    send_msg(WM_KEYDOWN, VK_END, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 6, "focus is on %d", (int)ret);
    for (i = 0, id = -1; i < ARRAYSIZE(order); i++)
    {
        id = send_msg(LVM_GETNEXTITEM, id, LVNI_VISIBLEORDER);
        CHECK(id == order[i], "%d: got %d", i, id);
    }
    ret = send_msg(LVM_GETNEXTITEM, id, LVNI_VISIBLEORDER);
    CHECK(ret == -1, "got %d", (int)ret);
    ret = send_msg(LVM_GETNEXTITEM, 3, LVNI_SAMEGROUPONLY);
    CHECK(ret == 7, "got %d", (int)ret);
    ret = send_msg(LVM_GETNEXTITEM, 7, LVNI_SAMEGROUPONLY);
    CHECK(ret == -1, "got %d", (int)ret);
    ret = send_msg(LVM_GETNEXTITEM, 2, 0);
    CHECK(ret == 3, "got %d", (int)ret);

    /* a click on a header selects the items of the group */
    click(header.left + 2, header.top + 2, 0);
    ret = send_msg(LVM_GETSELECTEDCOUNT, 0, 0);
    CHECK(ret == 3, "%d items are selected", (int)ret);
    for (i = 0; i < COUNT; i++)
    {
        ret = send_msg(LVM_GETITEMSTATE, i, LVIS_SELECTED);
        CHECK(!!ret == (item_groups[i] == 20), "item %d is %sselected", i, ret ? "" : "not ");
    }
    /* shift selects what is between the items on the screen */
    rect = item_rect(4);
    click(8, rect.top + 3, 0);
    rect = item_rect(0);
    click(8, rect.top + 3, MK_SHIFT);
    for (i = 0; i < COUNT; i++)
    {
        ret = send_msg(LVM_GETITEMSTATE, i, LVIS_SELECTED);
        CHECK(!!ret == (i == 0 || i == 4 || i == 5), "item %d is %sselected", i, ret ? "" : "not ");
    }

    /* collapsed groups */
    GetClientRect(list, &rect);
    width = rect.right;
    header = group_rect(20, LVGGR_HEADER);
    y = top_of(2);
    for (i = width - 1; i > width - 40; i--)
        if (hit_test(i, (header.top + header.bottom) / 2, &flags, LVM_HITTEST) == 20 && flags == LVHT_EX_GROUP_COLLAPSE)
            break;
    CHECK(i > width - 40, "no button found");
    memset(&group_info, 0, sizeof(group_info));
    click(i - 5, (header.top + header.bottom) / 2, 0);
    CHECK(group_info.count == 1 && group_info.id == 20, "got %d notifications, group %d", group_info.count,
          group_info.id);
    CHECK(group_info.old_state == LVGS_COLLAPSIBLE && group_info.new_state == (LVGS_COLLAPSIBLE | LVGS_COLLAPSED),
          "state %#x -> %#x", group_info.old_state, group_info.new_state);
    CHECK(send_msg(LVM_GETGROUPSTATE, 20, LVGS_COLLAPSED) == LVGS_COLLAPSED, "not collapsed");
    CHECK(top_of(2) == y - 3 * height, "moved from %d to %d", y, top_of(2));
    CHECK(!send_msg(LVM_ISITEMVISIBLE, 3, 0), "item 3 is visible");
    CHECK(send_msg(LVM_ISITEMVISIBLE, 2, 0), "item 2 isn't visible");
    ret = send_msg(LVM_GETNEXTITEM, 5, LVNI_BELOW);
    CHECK(ret == 2, "got %d", (int)ret);
    ret = send_msg(LVM_GETNEXTITEM, 2, LVNI_ABOVE);
    CHECK(ret == 5, "got %d", (int)ret);
    /* groups without LVGS_COLLAPSIBLE have no button */
    header = group_rect(10, LVGGR_HEADER);
    id = hit_test(i - 5, (header.top + header.bottom) / 2, &flags, LVM_HITTEST);
    CHECK(id == 10 && flags == LVHT_EX_GROUP_HEADER, "got %d, flags %#x", id, flags);
    header = group_rect(20, LVGGR_LABEL);
    send_msg(WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(header.left + 1, header.top + 2));
    send_msg(WM_LBUTTONUP, 0, MAKELPARAM(header.left + 1, header.top + 2));
    CHECK(group_info.count == 2 && !(group_info.new_state & LVGS_COLLAPSED), "not expanded");
    CHECK(top_of(2) == y, "moved to %d, not %d", top_of(2), y);

    /* hidden groups */
    group.mask = LVGF_STATE;
    group.state = group.stateMask = LVGS_HIDDEN;
    send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    header = group_rect(10, LVGGR_GROUP);
    CHECK(group_rect(30, LVGGR_HEADER).top == header.bottom, "group 20 needs space");
    group.state = 0;
    send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    group.state = group.stateMask = LVGS_NOHEADER;
    send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);
    CHECK(top_of(0) == header.bottom, "item at %d, not %ld", top_of(0), header.bottom);
    group.state = 0;
    send_msg(LVM_SETGROUPINFO, 20, (LPARAM)&group);

    /* the task link */
    group.mask = LVGF_TASK | LVGF_SUBTITLE | LVGF_FOOTER;
    group.pszTask = (WCHAR *)L"do it";
    group.pszSubtitle = (WCHAR *)L"more";
    group.pszFooter = (WCHAR *)L"the end";
    send_msg(LVM_SETGROUPINFO, 10, (LPARAM)&group);
    rect = group_rect(10, LVGGR_HEADER);
    CHECK(rect.bottom - rect.top > header.bottom - header.top - 3 * height, "no space for the subtitle");
    CHECK(group_rect(10, LVGGR_GROUP).bottom > item_rect(5).bottom, "no space for the footer");
    id = hit_test(20, item_rect(5).bottom + 3, &flags, LVM_HITTEST);
    CHECK(id == 10 && flags == LVHT_EX_GROUP_FOOTER, "got %d, flags %#x", id, flags);
    memset(&link_click, 0, sizeof(link_click));
    header = group_rect(10, LVGGR_LABEL);
    click(width - 12, header.top + 4, 0);
    CHECK(link_click.count == 1 && link_click.subitem == 10, "got %d clicks, group %d", link_click.count,
          link_click.subitem);

    /* the order of groups and items */
    ret = send_msg(LVM_SORTGROUPS, (WPARAM)compare_groups, 0x1234);
    CHECK(ret == 1, "got %d", (int)ret);
    check_order(sorted, ARRAYSIZE(sorted));
    insert.lvGroup.iGroupId = 15;
    send_msg(LVM_INSERTGROUPSORTED, (WPARAM)&insert, 0);
    group.mask = LVGF_GROUPID;
    send_msg(LVM_GETGROUPINFOBYINDEX, 3, (LPARAM)&group);
    CHECK(group.iGroupId == 15, "got group %d", group.iGroupId);
    CHECK(send_msg(LVM_GETGROUPCOUNT, 0, 0) == 5, "wrong number of groups");
    item.mask = LVIF_GROUPID;
    item.iItem = 8;
    item.iGroupId = 15;
    CHECK(send_msg(LVM_SETITEMW, 0, (LPARAM)&item), "can't set the group");
    CHECK(top_of(8) > top_of(7) && top_of(8) < top_of(1), "item 8 is at %d", top_of(8));

    /* groups of items that the program tells when it's asked */
    callbacks = 0;
    item.iGroupId = I_GROUPIDCALLBACK;
    CHECK(send_msg(LVM_SETITEMW, 0, (LPARAM)&item), "can't set the group");
    CHECK(top_of(8) > top_of(6) && top_of(8) < top_of(0), "item 8 is at %d", top_of(8));
    CHECK(callbacks > 0, "not asked for the group");
    item.iGroupId = 0;
    CHECK(send_msg(LVM_GETITEMW, 0, (LPARAM)&item) && item.iGroupId == 30, "wrong group %d", item.iGroupId);

    /* sorted items */
    for (i = 0; i < COUNT; i++)
    {
        item.mask = LVIF_PARAM | LVIF_GROUPID;
        item.iItem = i;
        item.lParam = i;
        item.iGroupId = item_groups[i];
        send_msg(LVM_SETITEMW, 0, (LPARAM)&item);
    }
    send_msg(LVM_REMOVEALLGROUPS, 0, 0);
    insert_groups();
    CHECK(send_msg(LVM_SORTITEMS, 0, (LPARAM)compare_items), "can't sort");
    /* item n is now COUNT - 1 - n */
    for (i = 0; i + 1 < ARRAYSIZE(reversed); i++)
    {
        int first = COUNT - 1 - reversed[i], second = COUNT - 1 - reversed[i + 1];
        if (item_groups[reversed[i]] == item_groups[reversed[i + 1]])
            CHECK(top_of(first) > top_of(second), "items %d and %d aren't sorted", reversed[i], reversed[i + 1]);
        else
            CHECK(top_of(first) < top_of(second), "groups of %d and %d aren't sorted", reversed[i], reversed[i + 1]);
    }

    /* removed items */
    y = top_of(COUNT - 1 - 2);
    send_msg(LVM_DELETEITEM, COUNT - 1 - 1, 0);
    CHECK(top_of(COUNT - 1 - 2) != y, "the next groups didn't move");
    send_msg(LVM_DELETEALLITEMS, 0, 0);
    CHECK(send_msg(LVM_GETGROUPCOUNT, 0, 0) == 4, "the groups are gone");
    DestroyWindow(list);
}

static void test_scrolling(void)
{
    SCROLLINFO info = { sizeof(info), SIF_ALL };
    LVITEMW item = { LVIF_GROUPID };
    int i, height;
    RECT rect, client, header;
    LRESULT ret;

    create_list(LVS_REPORT);
    insert_groups();
    send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    height = item_rect(1).bottom - item_rect(1).top;
    CHECK(!(GetWindowLongW(list, GWL_STYLE) & WS_VSCROLL), "there is a scroll bar");
    send_msg(WM_SETREDRAW, FALSE, 0);
    for (i = COUNT; i < 100; i++)
    {
        item.iItem = i;
        item.iGroupId = 10 + 10 * (i % 3);
        send_msg(LVM_INSERTITEMW, 0, (LPARAM)&item);
    }
    send_msg(WM_SETREDRAW, TRUE, 0);
    CHECK(GetWindowLongW(list, GWL_STYLE) & WS_VSCROLL, "no scroll bar");
    GetScrollInfo(list, SB_VERT, &info);
    CHECK(info.nPos == 0, "position %d", info.nPos);
    CHECK(info.nMax > 100 * height, "not in pixels: maximum %d", info.nMax);
    GetClientRect(list, &client);
    CHECK(send_msg(LVM_ENSUREVISIBLE, 98, FALSE), "failed");
    rect = item_rect(98);
    CHECK(rect.top >= 0 && rect.bottom <= client.bottom, "item 98 at %ld-%ld", rect.top, rect.bottom);
    CHECK(top_of(1) < 0, "not scrolled");
    ret = send_msg(LVM_GETTOPINDEX, 0, 0);
    CHECK(ret > COUNT && ret % 3 == 2, "top index %d", (int)ret);
    CHECK(send_msg(LVM_SCROLL, 0, -5), "failed");
    CHECK(top_of(98) == rect.top + 5, "scrolled from %ld to %d", rect.top, top_of(98));
    send_msg(WM_VSCROLL, SB_LINEUP, 0);
    CHECK(top_of(98) == rect.top + 5 + height, "scrolled from %ld to %d", rect.top, top_of(98));
    /* the header is shown too when going to the first item */
    CHECK(send_msg(LVM_ENSUREVISIBLE, 0, FALSE), "failed");
    header = group_rect(20, LVGGR_HEADER);
    CHECK(header.top >= 0, "the header is at %ld", header.top);
    /* page down reaches the end */
    item.stateMask = item.state = LVIS_FOCUSED | LVIS_SELECTED;
    send_msg(LVM_SETITEMSTATE, 1, (LPARAM)&item);
    for (i = 0; i < 20; i++)
    {
        int old = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
        send_msg(WM_KEYDOWN, VK_NEXT, 0);
        ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
        if (ret == old) break;
        rect = item_rect(ret);
        CHECK(rect.top >= 0 && rect.bottom <= client.bottom, "%d: item %d at %ld-%ld", i, (int)ret, rect.top,
              rect.bottom);
    }
    CHECK(i > 3 && i < 12, "%d pages", i);
    CHECK(ret == 98, "stopped at %d", (int)ret);
    for (i = 0; i < 20 && ret != 1; i++)
    {
        send_msg(WM_KEYDOWN, VK_PRIOR, 0);
        ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    }
    CHECK(ret == 1, "stopped at %d", (int)ret);
    /* back to lines */
    send_msg(LVM_ENSUREVISIBLE, 98, FALSE);
    send_msg(LVM_ENABLEGROUPVIEW, FALSE, 0);
    info.fMask = SIF_ALL;
    GetScrollInfo(list, SB_VERT, &info);
    CHECK(info.nMax == 99, "maximum %d", info.nMax);
    CHECK(info.nPos == 0, "position %d", info.nPos);
    DestroyWindow(list);
}

static void test_icons(DWORD style)
{
    int i, per_row, id;
    RECT rects[COUNT], client, header, label;
    LVITEMW item = { 0 };
    UINT flags;
    LRESULT ret;

    HIMAGELIST (WINAPI *pImageList_Create)(int, int, UINT, int, int) = (void *)GetProcAddress(comctl, "ImageList_Create");

    create_list(style | LVS_AUTOARRANGE);
    /* the size of the items depends on the images */
    send_msg(LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)pImageList_Create(32, 32, ILC_COLOR32, 1, 1));
    send_msg(LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)pImageList_Create(16, 16, ILC_COLOR32, 1, 1));
    insert_groups();
    send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    GetClientRect(list, &client);
    for (i = 0; i < COUNT - 1; i++) rects[i] = item_rect(i);
    header = group_rect(20, LVGGR_HEADER);
    CHECK(rects[1].top == rects[4].top && rects[4].left > rects[1].left, "items 1 and 4 aren't in a row");
    CHECK(rects[5].bottom <= header.top && rects[0].top >= header.bottom, "header from %ld to %ld", header.top,
          header.bottom);
    per_row = rects[5].top == rects[1].top ? 3 : 2;
    for (i = 0; i < COUNT - 1; i++)
        CHECK(rects[i].left >= 0 && rects[i].left < client.right, "item %d at %ld", i, rects[i].left);
    label.left = LVIR_LABEL;
    CHECK(send_msg(LVM_GETITEMRECT, 3, (LPARAM)&label), "no label");
    id = hit_test((label.left + label.right) / 2, (label.top + label.bottom) / 2, &flags, LVM_HITTEST);
    CHECK(id == 3 && (flags & LVHT_ONITEM), "got %d, flags %#x", id, flags);

    item.stateMask = item.state = LVIS_FOCUSED | LVIS_SELECTED;
    send_msg(LVM_SETITEMSTATE, 4, (LPARAM)&item);
    send_msg(WM_KEYDOWN, VK_DOWN, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == (per_row == 2 ? 5 : 3), "focus is on %d", (int)ret);
    send_msg(LVM_SETITEMSTATE, 5, (LPARAM)&item);
    send_msg(WM_KEYDOWN, VK_RIGHT, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 0, "focus is on %d", (int)ret);
    send_msg(WM_KEYDOWN, VK_LEFT, 0);
    ret = send_msg(LVM_GETNEXTITEM, -1, LVNI_FOCUSED);
    CHECK(ret == 5, "focus is on %d", (int)ret);

    /* the number of columns depends on the width */
    MoveWindow(list, 0, 0, (rects[4].left - rects[1].left) * 3 / 2, 400, TRUE);
    CHECK(top_of(4) > top_of(1), "still in a row");
    /* lists don't show groups */
    ret = send_msg(LVM_SETVIEW, LV_VIEW_LIST, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    CHECK(top_of(1) > top_of(0) && top_of(4) > top_of(3), "the items aren't in order");
    ret = send_msg(LVM_SETVIEW, LV_VIEW_DETAILS, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    CHECK(top_of(1) < top_of(0), "no groups shown");
    DestroyWindow(list);
}

static int count_pixels(HDC hdc, const RECT *rect, COLORREF color)
{
    int x, y, count = 0;

    for (y = rect->top; y < rect->bottom; y++)
        for (x = rect->left; x < rect->right; x++)
            if (GetPixel(hdc, x, y) == color) count++;
    return count;
}

static void print_list(HDC hdc)
{
    RECT rect = { 0, 0, 300, 400 };

    /* the list view leaves the background to others */
    FillRect(hdc, &rect, GetSysColorBrush(COLOR_WINDOW));
    send_msg(WM_PRINTCLIENT, (WPARAM)hdc, PRF_CLIENT);
}

static void test_drawing(void)
{
    HBITMAP bitmap;
    RECT rect, item;
    HFONT font;
    HDC hdc;
    int i, count;

    create_list(LVS_REPORT);
    /* without smooth edges, so that the colors are known */
    font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, L"Tahoma");
    send_msg(WM_SETFONT, (WPARAM)font, 0);
    insert_groups();
    send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);

    hdc = CreateCompatibleDC(NULL);
    bitmap = CreateBitmap(300, 400, 1, 32, NULL);
    SelectObject(hdc, bitmap);
    draw_result = CDRF_DODEFAULT;
    group_draws = 0;
    print_list(hdc);
    CHECK(group_draws == 3, "%d groups drawn", group_draws);
    for (i = 0; i < 3; i++) CHECK(group_ids[i] == 10 + 10 * i, "group %d is %d", i, group_ids[i]);
    rect = group_rect(20, LVGGR_LABEL);
    count = count_pixels(hdc, &rect, RGB(0, 51, 153));
    CHECK(count > 50, "%d pixels of text", count);
    rect.left = rect.right + 10;
    rect.right = 250;
    count = count_pixels(hdc, &rect, GetSysColor(COLOR_WINDOW));
    CHECK(count == (rect.right - rect.left) * (rect.bottom - rect.top - 1), "no line, %d pixels are empty", count);
    item = item_rect(7);
    item.right = 80;
    count = count_pixels(hdc, &item, GetSysColor(COLOR_WINDOWTEXT));
    CHECK(count > 30, "%d pixels of the item", count);

    draw_result = CDRF_SKIPDEFAULT;
    group_draws = 0;
    print_list(hdc);
    CHECK(group_draws == 3, "%d groups drawn", group_draws);
    rect = group_rect(20, LVGGR_LABEL);
    count = count_pixels(hdc, &rect, GetSysColor(COLOR_WINDOW));
    CHECK(count == (rect.right - rect.left) * (rect.bottom - rect.top), "the header was drawn");
    draw_result = CDRF_DODEFAULT;
    DeleteDC(hdc);
    DeleteObject(bitmap);
    DestroyWindow(list);
    DeleteObject(font);
}

static void test_tiles(void)
{
    HIMAGELIST (WINAPI *pImageList_Create)(int, int, UINT, int, int) = (void *)GetProcAddress(comctl, "ImageList_Create");
    UINT columns[2] = { 1 }, result[4];
    int formats[2] = { LVCFMT_LEFT }, result_formats[4], i, id;
    LVTILEINFO tile = { sizeof(tile), 1, 1, columns, formats };
    LVTILEVIEWINFO view = { sizeof(view), LVTVIM_TILESIZE | LVTVIM_COLUMNS | LVTVIM_LABELMARGIN };
    LVITEMW item = { LVIF_TEXT, 1, 1 };
    RECT rects[COUNT], icon, label;
    HBITMAP bitmap;
    UINT flags;
    LRESULT ret;
    HDC hdc;

    create_list(LVS_ICON);
    send_msg(LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)pImageList_Create(32, 32, ILC_COLOR32, 1, 1));
    item.pszText = (WCHAR *)L"second line";
    CHECK(send_msg(LVM_SETITEMTEXTW, 1, (LPARAM)&item), "can't set the text");
    ret = send_msg(LVM_SETTILEINFO, 0, (LPARAM)&tile);
    CHECK(ret == 1, "got %d", (int)ret);
    tile.iItem = COUNT;
    ret = send_msg(LVM_SETTILEINFO, 0, (LPARAM)&tile);
    CHECK(ret == 0, "got %d", (int)ret);
    ret = send_msg(LVM_SETVIEW, LV_VIEW_TILE, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    ret = send_msg(LVM_GETVIEW, 0, 0);
    CHECK(ret == LV_VIEW_TILE, "got %d", (int)ret);

    memset(result, 0xcc, sizeof(result));
    tile.iItem = 1;
    tile.cColumns = 4;
    tile.puColumns = result;
    tile.piColFmt = result_formats;
    send_msg(LVM_GETTILEINFO, 0, (LPARAM)&tile);
    CHECK(tile.cColumns == 1 && result[0] == 1 && result[1] == 0xcccccccc, "got %u columns, %#x %#x", tile.cColumns,
          result[0], result[1]);
    tile.iItem = 2;
    tile.cColumns = 4;
    send_msg(LVM_GETTILEINFO, 0, (LPARAM)&tile);
    CHECK(tile.cColumns == 0, "got %u columns", tile.cColumns);

    /* also as a part of the item */
    item.mask = LVIF_COLUMNS;
    item.iItem = 2;
    item.iSubItem = 0;
    item.cColumns = 2;
    columns[1] = 2;
    item.puColumns = columns;
    CHECK(send_msg(LVM_SETITEMW, 0, (LPARAM)&item), "can't set the columns");
    memset(result, 0xcc, sizeof(result));
    item.puColumns = result;
    item.cColumns = 4;
    CHECK(send_msg(LVM_GETITEMW, 0, (LPARAM)&item), "can't get the columns");
    CHECK(item.cColumns == 2 && result[1] == 2, "got %u columns, %u", item.cColumns, result[1]);

    send_msg(LVM_GETTILEVIEWINFO, 0, (LPARAM)&view);
    CHECK(!(view.dwFlags & LVTVIF_FIXEDSIZE), "flags %#lx", view.dwFlags);
    CHECK(view.sizeTile.cx > 60 && view.sizeTile.cx < 250 && view.sizeTile.cy >= 32 && view.sizeTile.cy < 80,
          "size %ld x %ld", view.sizeTile.cx, view.sizeTile.cy);
    view.dwFlags = LVTVIF_FIXEDSIZE;
    view.sizeTile.cx = 140;
    view.sizeTile.cy = 60;
    view.cLines = 2;
    ret = send_msg(LVM_SETTILEVIEWINFO, 0, (LPARAM)&view);
    CHECK(ret == 1, "got %d", (int)ret);
    memset(&view, 0, sizeof(view));
    view.cbSize = sizeof(view);
    view.dwMask = LVTVIM_TILESIZE | LVTVIM_COLUMNS;
    send_msg(LVM_GETTILEVIEWINFO, 0, (LPARAM)&view);
    CHECK(view.dwFlags == LVTVIF_FIXEDSIZE && view.sizeTile.cx == 140 && view.sizeTile.cy == 60 && view.cLines == 2,
          "flags %#lx, size %ld x %ld, %d lines", view.dwFlags, view.sizeTile.cx, view.sizeTile.cy, view.cLines);

    /* two in a row */
    for (i = 0; i < COUNT; i++) rects[i] = item_rect(i);
    for (i = 0; i < COUNT; i++)
        CHECK(rects[i].left == 140 * (i % 2) && rects[i].top == 60 * (i / 2) && rects[i].right == rects[i].left + 140 &&
              rects[i].bottom == rects[i].top + 60, "item %d at (%ld,%ld)-(%ld,%ld)", i, rects[i].left, rects[i].top,
              rects[i].right, rects[i].bottom);
    icon.left = LVIR_ICON;
    label.left = LVIR_LABEL;
    send_msg(LVM_GETITEMRECT, 1, (LPARAM)&icon);
    send_msg(LVM_GETITEMRECT, 1, (LPARAM)&label);
    CHECK(icon.right - icon.left == 32 && icon.bottom - icon.top == 32 && icon.top > rects[1].top,
          "icon (%ld,%ld)-(%ld,%ld)", icon.left, icon.top, icon.right, icon.bottom);
    CHECK(label.left >= icon.right && label.right <= rects[1].right && label.top > rects[1].top &&
          label.bottom < rects[1].bottom, "label (%ld,%ld)-(%ld,%ld)", label.left, label.top, label.right, label.bottom);
    id = hit_test(icon.left + 3, icon.top + 3, &flags, LVM_HITTEST);
    CHECK(id == 1 && flags == LVHT_ONITEMICON, "got %d, flags %#x", id, flags);
    id = hit_test(label.left + 3, label.bottom - 3, &flags, LVM_HITTEST);
    CHECK(id == 1 && flags == LVHT_ONITEMLABEL, "got %d, flags %#x", id, flags);
    ret = send_msg(LVM_GETNEXTITEM, 3, LVNI_ABOVE);
    CHECK(ret == 1, "got %d", (int)ret);
    ret = send_msg(LVM_GETNEXTITEM, 2, LVNI_TORIGHT);
    CHECK(ret == 3, "got %d", (int)ret);

    /* the second line is drawn in a color between those of the text and the background */
    hdc = CreateCompatibleDC(NULL);
    bitmap = CreateBitmap(300, 400, 1, 32, NULL);
    SelectObject(hdc, bitmap);
    print_list(hdc);
    label.top = (label.top + label.bottom) / 2 + 1;
    i = (label.right - label.left) * (label.bottom - label.top) - count_pixels(hdc, &label, GetSysColor(COLOR_WINDOW));
    CHECK(i > 40, "only %d pixels in the second line", i);
    CHECK(!count_pixels(hdc, &label, GetSysColor(COLOR_WINDOWTEXT)), "the second line isn't gray");
    DeleteDC(hdc);
    DeleteObject(bitmap);

    /* with groups */
    insert_groups();
    send_msg(LVM_ENABLEGROUPVIEW, TRUE, 0);
    CHECK(top_of(1) == top_of(4) && top_of(5) == top_of(1) + 60 && top_of(0) > top_of(5) + 60,
          "items at %d, %d, %d, %d", top_of(1), top_of(4), top_of(5), top_of(0));

    ret = send_msg(LVM_SETVIEW, LV_VIEW_ICON, 0);
    CHECK(ret == 1, "got %d", (int)ret);
    CHECK(item_rect(1).right - item_rect(1).left < 140, "still as large");
    DestroyWindow(list);
}

static HANDLE create_context(void)
{
    static const char manifest[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
        "<assemblyIdentity version=\"1.0.0.0\" name=\"listgroup\" type=\"win32\"/>"
        "<dependency><dependentAssembly><assemblyIdentity type=\"win32\""
        " name=\"Microsoft.Windows.Common-Controls\" version=\"6.0.0.0\" processorArchitecture=\"*\""
        " publicKeyToken=\"6595b64144ccf1df\" language=\"*\"/></dependentAssembly></dependency></assembly>";
    WCHAR dir[MAX_PATH], path[MAX_PATH];
    ACTCTXW context = { sizeof(context) };
    HANDLE file, ret;
    DWORD size;

    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"lvg", 0, path);
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(file, manifest, sizeof(manifest) - 1, &size, NULL);
    CloseHandle(file);
    context.lpSource = path;
    ret = CreateActCtxW(&context);
    CHECK(ret != INVALID_HANDLE_VALUE, "no context, error %lu", GetLastError());
    DeleteFileW(path);
    return ret;
}

static void load_controls(void)
{
    INITCOMMONCONTROLSEX init = { sizeof(init), ICC_LISTVIEW_CLASSES };
    BOOL (WINAPI *pInitCommonControlsEx)(const INITCOMMONCONTROLSEX *);

    comctl = LoadLibraryW(L"comctl32.dll");
    pInitCommonControlsEx = (void *)GetProcAddress(comctl, "InitCommonControlsEx");
    pInitCommonControlsEx(&init);
}

int main(void)
{
    WNDCLASSW cls = { 0, parent_proc, 0, 0, GetModuleHandleW(NULL), NULL, NULL, NULL, NULL, L"listgroup" };
    ULONG_PTR cookie;
    HANDLE context;

    RegisterClassW(&cls);
    parent = CreateWindowW(L"listgroup", L"groups", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 400, 500, NULL, NULL, NULL,
                           NULL);
    load_controls();
    RUN(test_old_version);

    context = create_context();
    ActivateActCtx(context, &cookie);
    load_controls();
    RUN(test_messages);
    RUN(test_report);
    RUN(test_scrolling);
    RUN(test_drawing);
    RUN(test_tiles);
    test_icons(LVS_ICON);
    test_icons(LVS_SMALLICON);
    DeactivateActCtx(0, cookie);
    DestroyWindow(parent);
    return finish("listgroup");
}
