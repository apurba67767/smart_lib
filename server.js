require("dotenv").config();
const { GoogleGenerativeAI } = require("@google/generative-ai");
const genAI = new GoogleGenerativeAI(process.env.GEMINI_API_KEY);
const express = require("express");
const http = require("http");
const path = require("path");
const fs = require('fs');

const db = require("./db/database");
const ws = require("./ws/websocket");
const { searchBooks } = require("./ai/search"); // Cleaned up double-import

const app = express();
const server = http.createServer(app);

app.use(express.json());
app.use(express.static(path.join(__dirname, "public")));

// Explicitly serve the frontend when visiting the root URL
app.get("/", (req, res) => {
    res.sendFile(path.join(__dirname, "public", "index.html"), (err) => {
        if (err) {
            console.error("Error serving index.html:", err);
            res.status(500).send("index.html not found in the public folder!");
        }
    });
});

// --- WebSocket Message Handler ---
ws.setMessageHandler((id, type, msg, clientWs) => {
    switch (msg.cmd) {
        // ESP32: RFID scanned
        case "rfid_scan": {
            const { rfid_uid } = msg;
            const book = db.getBookByRFID(rfid_uid);
            if (book) {
                // Known book: light up its current position (return mode)
                ws.send(clientWs, {
                    cmd: "highlight_book",
                    led_index: book.led_index,
                    color: "yellow",
                    book_id: book.id,
                    title: book.title,
                });
                ws.broadcastToBrowsers({ cmd: "book_found", book });
            } else {
                // Unknown: register mode
                ws.send(clientWs, { cmd: "unknown_rfid", rfid_uid });
                ws.broadcastToBrowsers({ cmd: "register_prompt", rfid_uid });
            }
            break;
        }
        
        // ESP32: slot selected via buttons
        case "slot_selected": {
            const { book_id, shelf_id, row, col } = msg;
            const shelf = db.getShelfById(shelf_id);
            if (!shelf) {
                ws.send(clientWs, { cmd: "error", message: "Invalid shelf" });
                break;
            }
            const led_index = shelf.led_start + row * shelf.cols + col;
            const free = db.isSlotFree(shelf_id, row, col);
            if (!free) {
                ws.send(clientWs, { cmd: "slot_occupied", led_index, row, col });
            } else {
                const updated = db.moveBook(book_id, shelf_id, row, col, led_index);
                ws.send(clientWs, { cmd: "relocation_confirmed", led_index, book: updated });
                ws.broadcastToBrowsers({ cmd: "book_moved", book: updated });
            }
            break;
        }

        // AI Vision Alerts
        case "shelf_pickup": {
            console.log(`\n AI Vision Alert: '${msg.title}' was picked up!`);
            try {
                db.run("UPDATE books SET status = 'Picked Up', last_moved_at = CURRENT_TIMESTAMP WHERE title = ?", [msg.title]);
                saveDatabase();
            } catch (err) {
                console.error("Error updating status:", err.message);
            }
            break;
        }
        case "shelf_return": {
            console.log(`\n AI Vision Alert: '${msg.title}' was returned to the shelf.`);
            try {
                db.run("UPDATE books SET status = 'On Shelf', last_moved_at = CURRENT_TIMESTAMP WHERE title = ?", [msg.title]);
                saveDatabase();
            } catch (err) {
                console.error("Error updating status:", err.message);
            }
            break;
        }
        default:
            console.log(`[WS] Unhandled cmd: ${msg.cmd}`);
    }
});

// --- REST API ---

app.get("/api/books", (req, res) => {
    res.json(db.getBooks());
});

app.get("/api/shelves", (req, res) => {
    res.json(db.getShelves());
});

// Merged and Corrected Search Route
app.post("/api/search", async (req, res) => {
    const { query } = req.body;
    if (!query?.trim()) return res.status(400).json({ error: "query is required" });
    
    try {
        const bookContext = db.buildBookContext();
        if (bookContext === "The library is currently empty.") {
             return res.status(400).json({ error: "Library database is empty! Add some books first." });
        }
        
        const result = await searchBooks(query, bookContext);
        
        if (result.matches?.length > 0) {
            const top = result.matches[0];
            ws.broadcastToESP32({
                cmd: "highlight_book",
                led_index: top.led_index,
                color: "green",
                book_id: top.id,
            });
            res.json({ success: true, result, bookId: top.id });
        } else {
            res.status(404).json({ error: "No match found in library", result });
        }
    } catch (err) {
        console.error("[Search] Error:", err.message);
        res.status(500).json({ error: "Search failed", detail: err.message });
    }
});

app.post("/api/books/register", (req, res) => {
    const { rfid_uid, title, author, genre, shelf_id } = req.body;
    if (!rfid_uid || !title || !author || !genre) {
        return res.status(400).json({ error: "rfid_uid, title, author, genre are required" });
    }
    if (db.getBookByRFID(rfid_uid)) {
        return res.status(409).json({ error: "Book with this RFID already registered" });
    }
    const targetShelf = shelf_id ? db.getShelfById(shelf_id) : db.findLeastFullShelf();
    if (!targetShelf) return res.status(500).json({ error: "No shelves available" });
    
    const slot = db.allocateSlot(targetShelf.id);
    if (!slot) return res.status(507).json({ error: "Shelf is full" });
    
    const book = db.addBook({
        rfid_uid, title, author, genre,
        shelf_id: targetShelf.id,
        shelf_row: slot.row,
        shelf_col: slot.col,
        led_index: slot.led_index,
    });
    
    ws.broadcastToESP32({
        cmd: "highlight_new",
        led_index: slot.led_index,
        color: "blue",
        book_id: book.id,
    });
    res.status(201).json({ book, slot });
});
// POST /api/books/:id/locate - Light up a specific book's LED solid for 10 seconds
app.post("/api/books/:id/locate", (req, res) => {
    const book = db.getBookById(parseInt(req.params.id));
    if (!book) return res.status(404).json({ error: "Book not found" });
    
    // Broadcast instantly to the ESP32
    ws.broadcastToESP32({
        cmd: "highlight_book",
        led_index: book.led_index,
        color: "green"
    });
    
    res.json({ success: true, message: "Locating book on physical shelf" });
});
app.post("/api/books/:id/relocate", async (req, res) => {
    const book = db.getBookById(parseInt(req.params.id));
    if (!book) return res.status(404).json({ error: "Book not found" });
    
    ws.broadcastToESP32({
        cmd: "start_relocation",
        book_id: book.id,
        current_led: book.led_index,
        shelf_id: book.shelf_id,
    });
    ws.broadcastToESP32({
        cmd: "highlight_book",
        led_index: book.led_index,
        color: "yellow",
        book_id: book.id,
    });
    res.json({ message: "Relocation mode started", book });
});

app.post("/api/books/:id/move", (req, res) => {
    const { shelf_id, row, col } = req.body;
    const book_id = parseInt(req.params.id);
    const shelf = db.getShelfById(shelf_id);
    
    if (!shelf) return res.status(400).json({ error: "Invalid shelf" });
    if (!db.isSlotFree(shelf_id, row, col)) {
        return res.status(409).json({ error: "Slot is already occupied" });
    }
    
    const led_index = shelf.led_start + row * shelf.cols + col;
    const updated = db.moveBook(book_id, shelf_id, row, col, led_index);
    
    ws.broadcastToESP32({
        cmd: "relocation_confirmed",
        led_index,
        book: updated,
    });
    res.json({ book: updated });
});

app.get("/api/books/:id", (req, res) => {
    const book = db.getBookById(parseInt(req.params.id));
    if (!book) return res.status(404).json({ error: "Not found" });
    res.json(book);
});

app.get("/api/status", async (req, res) => {
    res.json({
        status: "ok",
        esp32_connected: ws.getConnectedESP32Count ? ws.getConnectedESP32Count() : 0,
        books: db.getBooks().length,
        shelves: db.getShelves().length,
    });
});

function saveDatabase() {
    try {
        const data = db.export();
        const buffer = Buffer.from(data);
        const dbPath = path.join(__dirname, "library.db");
        fs.writeFileSync(dbPath, buffer);
        console.log("Database changes saved permanently.");
    } catch (err) {
        console.error("Failed to save database:", err);
    }
}

app.post('/api/books/ai-insert', async (req, res) => {
    try {
        const { prompt } = req.body;
        if (!prompt) return res.status(400).json({ error: "Please provide a prompt." });
        
        const model = genAI.getGenerativeModel({ model: "gemini-1.5-flash" }); // Corrected Model Name
        const aiPrompt = `Extract book details returning ONLY valid JSON with keys: "title", "author", "genre", "shelf_id", "shelf_row", "shelf_col", and "led_index". 
        - All shelf/matrix values must be numbers. 
        - If author or genre are not explicitly stated, infer them from the prompt or return "Unknown". 
        - If shelf_id, shelf_row, shelf_col, or led_index are not mentioned, default them to 1.
        Request: "${prompt}"`;
        
        const response = await model.generateContent(aiPrompt);
        let textResponse = response.response.text().trim();
        // Regex to strip markdown blocks safely
        textResponse = textResponse.replace(/^```json\s*/i, '').replace(/```\s*$/i, '');
        const bookData = JSON.parse(textResponse);
        
        const dummyRFID = "AI_" + Date.now();
        db.run(
            `INSERT INTO books (rfid_uid, title, author, genre, shelf_id, shelf_row, shelf_col, led_index) VALUES (?, ?, ?, ?, ?, ?, ?, ?)`,
            [
                dummyRFID,
                bookData.title || "Unknown Title",
                bookData.author || "Unknown Author",
                bookData.genre || "Unknown Genre",
                bookData.shelf_id || 1,
                bookData.shelf_row || 1,
                bookData.shelf_col || 1,
                bookData.led_index || 1
            ]
        );
        saveDatabase();
        
        res.json({
            success: true,
            message: "Book added via AI!",
            data: {
                title: bookData.title || "Unknown Title",
                author: bookData.author || "Unknown Author",
                location: `Shelf ${bookData.shelf_id || 1}, Row ${bookData.shelf_row || 1}, Col ${bookData.shelf_col || 1}`,
                led: bookData.led_index || 1
            }
        });
    } catch (err) {
        res.status(500).json({ error: "Failed AI insertion: " + err.message });
    }
});

app.delete('/api/books/:id', (req, res) => {
    try {
        db.run('DELETE FROM books WHERE id = ?', [parseInt(req.params.id)]);
        res.json({ success: true, message: `Book ID ${req.params.id} successfully deleted.` });
    } catch (err) {
        res.status(500).json({ error: err.message });
    }
});

app.patch('/api/books/:id/move', (req, res) => {
    try {
        const bookId = parseInt(req.params.id);
        const { new_shelf_id } = req.body;
        if (!new_shelf_id) return res.status(400).json({ error: "Provide a new_shelf_id." });
        
        const getSource = db.prepare('SELECT * FROM books WHERE id = ?');
        const sourceBook = getSource.getAsObject([bookId]);
        getSource.free();
        
        if (!sourceBook.id) return res.status(404).json({ error: "Source book not found." });
        if (sourceBook.shelf_id == new_shelf_id) return res.status(400).json({ error: "Book is already on this shelf." });
        
        const getOccupant = db.prepare('SELECT * FROM books WHERE shelf_id = ?');
        const occupantBook = getOccupant.getAsObject([new_shelf_id]);
        getOccupant.free();
        
        if (occupantBook.id) {
            db.run('UPDATE books SET shelf_id = ? WHERE id = ?', [sourceBook.shelf_id, occupantBook.id]);
            db.run('UPDATE books SET shelf_id = ? WHERE id = ?', [new_shelf_id, bookId]);
            res.json({ success: true, message: `Occupied shelf! Swapped Book ${bookId} with Book ${occupantBook.id}.` });
        } else {
            db.run('UPDATE books SET shelf_id = ? WHERE id = ?', [new_shelf_id, bookId]);
            res.json({ success: true, message: `Book ${bookId} moved to empty shelf ${new_shelf_id}.` });
        }
    } catch (err) {
        res.status(500).json({ error: err.message });
    }
});

const PORT = process.env.PORT || 3000;
async function start() {
    await db.initDB();
    if(ws.initWebSocket) ws.initWebSocket(server); // Added safety check in case ws isn't ready
    
    server.listen(PORT, "0.0.0.0", () => {
        console.log(`\nSmart Library running at http://localhost:${PORT}`);
        console.log(`WebSocket: ws://localhost:${PORT}`);
        console.log(`ESP32 connects to: ws://localhost:${PORT}/?esp32=1\n`);
    });
}
start().catch(console.error);