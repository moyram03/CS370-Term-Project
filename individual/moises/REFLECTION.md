Individual Reflection - Moies Ramirez-Castaneda

### Where Claude Was Most Reliable
Throughout this project, I found Claude to be most reliable when helping me develop and test the custom storage mechanism. Claude was most reliable when it wsa explaining how different parts of the code worked, creating unit tests, and identifying edge cases that I might have not considered. That was useful during the implementation of the crash recovery and the 30-day retention policy. 

It's also helpful that Claude was good when developing the storage benchmark. Instead of having it implement everything at once, I was able to break the implentation down into smaller stages. This allowed me to review the changed, run tets, and verify that everything worked before moving on. 

### Where Claude Was Least Reliable
Claude was least reliable when it came to making assumptions without fully understand the requirments or the environment we were working in. For example, at the beginning of the project, I asked Claude to create the files we needed for our project. Instead of jsut creating the empty files it started creating a whole system. I had to reject the changes and restart my prompts because we hadn't finalized our design decisions. Then we started again and was able to get through the project at that moment. 

### A Bug I Caught
One bug that came up with Claude's Ai assistance was the way it calculated percentiles for the storage benchmark. If the number of samples was too large, the calculation could exceeed maximum value an integer could hold and return an incorrect result. 

I asked Claude to change the calculation and add more tests to make sure it worked with larger numbers. I noticed now that even if the code passes the intital tests, theres can still be problems to overlook. It also showed me the importance of reviewing and actually being able to understand what Claude generated for us.