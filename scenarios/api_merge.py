#!/usr/bin/env python3
"""Scenario: nested API payload assembly (same I/O as api_merge.mou)."""
import json
from collections import defaultdict
from pathlib import Path

users = json.loads(Path("scenarios/fixtures/api/users.json")
                   .read_text(encoding="utf-8"))
orders = json.loads(Path("scenarios/fixtures/api/orders.json")
                    .read_text(encoding="utf-8"))
names = {u["id"]: u["name"] for u in users}
regions = {u["id"]: u["region"] for u in users}
totals, region_totals = defaultdict(int), defaultdict(int)
paid = paid_cents = 0
for order in orders:
    if order["status"] != "paid":
        continue
    cents = sum(i["qty"] * i["price_cents"] for i in order["items"])
    paid += 1
    paid_cents += cents
    totals[order["user_id"]] += cents
    region_totals[regions[order["user_id"]]] += cents
top_id, top_cents = sorted(totals.items(),
                           key=lambda kv: (-kv[1], names[kv[0]]))[0]
summary = {
    "users": len(users),
    "users_without_email": sum(1 for u in users if not u.get("email")),
    "orders": len(orders),
    "paid_orders": paid,
    "paid_cents": paid_cents,
    "avg_paid_cents": round(paid_cents / paid, 2),
    "top_user": names[top_id],
    "top_user_cents": top_cents,
    "region_cents": dict(sorted(region_totals.items(),
                                 key=lambda kv: (-kv[1], kv[0]))),
}
out = json.dumps(summary, indent=2) + "\n"
Path("scenarios/work/api_merge.json").write_text(out, encoding="utf-8")
print(out, end="")
