<div align="center">

# ezdb Desktop

**A relational database you can see, click, and query — written in pure C++, zero dependencies.**

One header for storage, one header for SQL, one `.cpp` file for a full graphical app
that runs entirely in your browser. No install, no config, no external libraries.

![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![Dependencies](https://img.shields.io/badge/dependencies-zero-brightgreen)
![Platform](https://img.shields.io/badge/platform-macOS%20%7C%20Linux%20%7C%20Windows-lightgrey)
![License](https://img.shields.io/badge/license-MIT-blue)
![Single binary](https://img.shields.io/badge/binary-%3C700KB-orange)

<img src="screenshots/01-home.png" alt="ezdb Desktop home screen" width="850">

</div>

## What is this?

ezdb is a small relational database engine and a full graphical desktop app,
built from scratch in standard C++17 with **no third-party libraries at
all** — not even for the web server or the UI. Run one binary, and a real
application opens in your browser: a table browser, a live entity-relationship
diagram, a SQL console, and a point-and-click query builder.

It was built as a learning project — to show that a relational database with
primary keys, foreign keys, joins, and referential integrity doesn't need to
be a black box. The entire engine is a few thousand lines of readable,
commented C++ you can open and understand in an afternoon.

## ✨ Features

- 🗂️ **Real tables** with typed columns and an auto-incrementing primary key (`id`)
- 🔗 **Relationships that are actually enforced**
  - **One-to-many** — a normal foreign key (`orders.user_id → users.id`)
  - **One-to-one** — a foreign key marked `UNIQUE`
  - **Many-to-many** — a junction table with two foreign keys, queried with chained `JOIN`s
  - Invalid links, and deleting something still referenced elsewhere, are rejected automatically
- 🗺️ **Visual schema diagram** — every table and how it connects, with drag-to-rearrange and hover-to-highlight
- 💻 **A real SQL dialect** — `SELECT … FROM … JOIN … WHERE … ORDER BY … LIMIT`, `INSERT`, `UPDATE`, `DELETE`, `CREATE TABLE … REFERENCES … UNIQUE`, `DROP TABLE`
- 🖱️ **Query Builder** — build the same queries by clicking, with the generated SQL shown live as you go
- 💾 **Plain CSV storage** — every table is a `.csv` file you can open in Excel; the whole database is just a folder
- 📦 **One dependency: nothing** — standard C++17 + POSIX sockets, nothing else

## 📸 Screenshots

<table>
<tr>
<td width="50%">

**Entity-relationship diagram**
Every table, its columns, and how they're linked — one-to-many, one-to-one,
and many-to-many are all drawn differently. Drag any table to rearrange the
diagram; the connecting lines follow.

<img src="screenshots/02-schema.png" alt="Schema view">

</td>
<td width="50%">

**SQL Console**
Write real SQL, including multi-table joins, and see the results instantly.

<img src="screenshots/03-sql-console.png" alt="SQL console">

</td>
</tr>
<tr>
<td width="50%">

**Query Builder**
Pick a table, chain joins across a junction table, check off columns, add
filters — all by clicking. The SQL it will run is always shown.

<img src="screenshots/04-query-builder.png" alt="Query builder">

</td>
<td width="50%">

**Table browser**
Foreign-key columns become dropdowns showing the linked record, not just a
bare id.

<img src="screenshots/05-table-view.png" alt="Table view">

</td>
</tr>
</table>

## 🚀 Quick start

```bash
git clone https://github.com/ErTasselli/ezdb.git
cd ezdb
clang++ -std=c++17 app.cpp -o ezdb-app   # g++ works too, on Linux/Windows
./ezdb-app
```

Open **http://localhost:8080** — that's it. Your data is saved automatically
to a `mydata/` folder next to the binary.

```bash
./ezdb-app path/to/folder 9090   # use a different data folder / port
```

## 🧠 How it works

| Concept      | What it actually is on disk                              |
|--------------|-------------------------------------------------------------|
| **Database** | a folder (e.g. `mydata/`)                                    |
| **Table**    | a `.csv` file inside that folder                              |
| **Record**   | one row of the file, with an automatic `id` primary key       |
| **Schema**   | `schema.txt`, tracking every foreign key and its type          |

`app.cpp` is a tiny embedded HTTP server (built on raw POSIX sockets) that
serves a single-page app and a small JSON API. The engine underneath is two
header-only libraries:

```
ezdb.hpp   →  storage: Database, Table, Record, foreign keys, CSV I/O
ezsql.hpp  →  a hand-written tokenizer + parser + executor for the SQL dialect
app.cpp    →  HTTP server + the entire browser UI (HTML/CSS/JS as a C++ string)
```

## 🔗 Relationships

```sql
-- one-to-many: many orders can belong to the same user
CREATE TABLE orders (product, total, user_id REFERENCES users)

-- one-to-one: UNIQUE means no two profiles can point to the same user
CREATE TABLE profiles (bio, user_id REFERENCES users UNIQUE)

-- many-to-many: a junction table with two foreign keys
CREATE TABLE enrollments (student_id REFERENCES students, course_id REFERENCES courses)

-- querying across it with chained joins
SELECT students.name, courses.title
FROM enrollments
JOIN students ON enrollments.student_id = students.id
JOIN courses  ON enrollments.course_id  = courses.id
```

Try to delete a `user` that still has `orders`, or a table that's still
referenced elsewhere, and the engine refuses with a clear error — no
orphaned data, no manual bookkeeping.

## 🧩 Using the engine in your own C++ project

`ezdb.hpp` (and `ezsql.hpp` for the query language) are header-only — copy
them into your project and `#include` them:

```cpp
#include "ezdb.hpp"

int main() {
    ezdb::Database db("mydata");
    auto* users = db.getTable("users");
    if (!users) users = db.createTable("users", {"name", "email"});

    long id = users->insert({{"name", "Anna"}, {"email", "anna@x.com"}});
    users->update(id, {{"email", "new@x.com"}});
    auto record = users->findById(id);          // std::optional<Record>
    users->remove(id);
}
```

```cpp
#include "ezdb.hpp"
#include "ezsql.hpp"

ezdb::Database db("mydata");
ezsql::QueryResult result = ezsql::execute(db, "SELECT * FROM users WHERE age >= 18");
```

The tables are plain CSV, so any other language can read them directly too:

```python
import csv
with open("mydata/users.csv") as f:
    for row in csv.DictReader(f):
        print(row["name"], row["email"])
```

## 🔖 Deep links

Every view can be opened directly by URL — handy for bookmarks or sharing a query:

```
http://localhost:8080/?view=schema
http://localhost:8080/?view=sql&sql=SELECT * FROM users
http://localhost:8080/?view=qb&table=orders&join=users
http://localhost:8080/?view=table&table=orders
```

## 📁 Project structure

| File        | Purpose                                                          |
|-------------|--------------------------------------------------------------------|
| `ezdb.hpp`  | Storage engine — tables, records, foreign keys, CSV persistence   |
| `ezsql.hpp` | The SQL-like query language — tokenizer, parser, executor          |
| `app.cpp`   | Embedded web server + the entire browser UI                        |
| `ezdb-app`  | The compiled program                                                |
| `mydata/`   | Your database — created automatically on first run                 |

## ⚠️ Limits (by design)

This is a learning-scale engine, not a production database:

- The whole table is loaded into memory — fine for thousands of rows, not millions
- Values are stored as text; numeric-looking values are compared/sorted as numbers automatically
- One process at a time should write to a given data folder
- No transactions, no concurrent-write locking

## 🤝 Contributing

Issues and pull requests are welcome — this project is meant to stay small
and readable, so please keep additions in that spirit (no new dependencies,
clear comments for anything non-obvious).

## License

MIT — see [LICENSE](LICENSE).

---

<div align="center">
If you found this useful or interesting, consider giving it a ⭐ — it helps other people find it.
</div>
