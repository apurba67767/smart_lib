async function testConnection() {
    try {
        const res = await fetch('https://jsonplaceholder.typicode.com/todos/1');
        const data = await res.json();
        console.log("Node fetch success! Data:", data);
    } catch (err) {
        console.error("Node fetch failed:", err);
    }
}
testConnection();