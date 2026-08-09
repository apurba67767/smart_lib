require('dotenv').config();
const { GoogleGenAI } = require('@google/genai');

async function testGemini() {
    try {
        console.log("Checking API Key:", process.env.GEMINI_API_KEY ? "Loaded successfully! (Length: " + process.env.GEMINI_API_KEY.length + ")" : "MISSING/UNDEFINED!");
        
        const ai = new GoogleGenAI({ apiKey: process.env.GEMINI_API_KEY });
        
        console.log("Attempting to connect to Gemini API...");
        const response = await ai.models.generateContent({
            model: 'gemini-3.5-flash',
            contents: 'Hello, are you working?',
        });
        
        console.log("Success! Response from Gemini:", response.text);
    } catch (err) {
        console.error("Detailed Connection Error:", err);
    }
}

testGemini();