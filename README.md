# GBA2MID
Game Boy Advance to MIDI/tracker/sample converter

GBA2MID (not to be confused with the old GBA2MIDI project) aims to be the most compatible tool that extracts and converts music and samples from Game Boy Advance (GBA) ROMs to MIDI, WAV, SF2, MOD/XM/S3M, and other common audio file formats depending on the game.
It is a simple-to-use command-line tool - just run the program with a ROM and all the relevant music and sample files will be outputted. For many games, a SF2 SoundFont file will also be generated which can be played with the MIDI files in Foobar2000's BASSMIDI plugin. For more optional parameters, see the "Usage" running the program, which will allow you to control how the SF2 files are mapped for ROMs that use more than 128 voicegroups.

As it is in its early stages, compatibility is still fairly limited, mostly only working with those using the common MediaPlayer2000 sound engine including some non-standard versions, but the compatibility is planned to get much higher in the near future as more games' engines are added.
The full compatibility list can be found here:
https://docs.google.com/spreadsheets/d/1cBLgUCgHmpB9FBpEIAlZ7d9m178mqSBm/edit?usp=sharing&ouid=114069452486751896019&rtpof=true&sd=true

Credit to Bregalad for the GBAMusRiper tool and some documentation on the MP2K sound engine.