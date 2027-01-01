from flask import Flask, render_template

app = Flask(__name__)

@app.route("/")
def home():
    # Pass custom data or links to your HTML template
    links = [
        {"name": "Router Admin", "url": "http://192.168.1.1"},
        {"name": "Local Media", "url": "http://localhost:8096"}
    ]
    return render_template("index.html", links=links)

if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000)
